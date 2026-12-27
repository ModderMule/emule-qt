/// @file tst_UsenetDetailsDialog.cpp
/// @brief The release details view behind double-click and the Details… entry.
///
/// Driven through applyDetails() with hand-built CBOR rather than a daemon: what
/// is worth pinning is how one GetUsenetItemDetails reply becomes a header and a
/// table — in particular the two ways a wrong answer here is *plausible*, an
/// unassessed health reading as 100% and a per-release fact quietly taken from
/// one file when the files disagree.

#include "MockCore.h"
#include "RarFixtures.h"

#include "dialogs/ArchivePreviewPage.h"
#include "dialogs/ArchivePreviewPanel.h"
#include "controls/UsenetQueueModel.h"
#include "dialogs/MediaInfoDialog.h"
#include "dialogs/MediaInfoPage.h"
#include "dialogs/MediaInfoPanel.h"
#include "dialogs/UsenetDetailsDialog.h"
#include "prefs/Preferences.h"

#include "app/IpcClient.h"

#include <QCborArray>
#include <QCborMap>
#include <QComboBox>
#include <QFile>
#include <QLabel>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>

#include <algorithm>

using namespace eMule;

namespace {

QCborMap file(const QString& name, qint64 size, int percent, int done, int total,
              int missing, bool isPar2, const QString& poster,
              const QStringList& groups, qint64 date = 1700000000)
{
    QCborArray g;
    for (const QString& s : groups)
        g.append(s);
    return QCborMap{
        {QStringLiteral("name"),           name},
        {QStringLiteral("size"),           size},
        {QStringLiteral("percent"),        percent},
        {QStringLiteral("doneSegments"),   done},
        {QStringLiteral("segmentCount"),   total},
        {QStringLiteral("missingSegments"), missing},
        {QStringLiteral("isPar2"),         isPar2},
        {QStringLiteral("poster"),         poster},
        {QStringLiteral("groups"),         g},
        {QStringLiteral("date"),           date},
        {QStringLiteral("finalPath"),      QString()},
        {QStringLiteral("relPath"),        QString()},
        {QStringLiteral("subject"),        name},
        {QStringLiteral("finalized"),      percent >= 100},
    };
}

QCborMap details(const QCborArray& files, int healthPercent, bool healthProbed = false)
{
    return QCborMap{
        {QStringLiteral("id"),           QStringLiteral("item")},
        {QStringLiteral("name"),         QStringLiteral("Some.Release.2026")},
        {QStringLiteral("status"),       1},
        {QStringLiteral("statusText"),   QStringLiteral("Downloading")},
        {QStringLiteral("totalBytes"),   qint64(4200000000LL)},
        {QStringLiteral("segmentCount"), 6102},
        {QStringLiteral("doneSegments"), 5984},
        {QStringLiteral("healthPercent"), healthPercent},
        {QStringLiteral("healthProbed"), healthProbed},
        {QStringLiteral("files"),        files},
    };
}

/// Header values are found by object name. Finding them by position among the
/// form's children would pass for the wrong reason: QFormLayout creates its own
/// label per row, so the child order interleaves labels and values.
QLabel* headerValue(QWidget* w, const char* name)
{
    return w->findChild<QLabel*>(QString::fromLatin1(name));
}

} // namespace

class tst_UsenetDetailsDialog : public QObject {
    Q_OBJECT

private slots:
    void everyNzbFileBecomesARow();
    void anUnassessedHealthNeverRendersAsAHundredPercent();
    void aReleaseWideFactSaysSoWhenTheFilesDisagree();
    void sizeAndArticleColumnsSortByMagnitudeNotByText();
    void theNameColumnStillSortsAsAName();
    void recoveryVolumesAreListedButGreyed();
    void aSkippedFileIsUncheckedAndPar2HasNoBoxToClear();
    void aRarSetIsListedVolumeByVolume();
    void aSplitArchiveIsListedAcrossItsMissingPieces();
    void theArchivePreviewTabFollowsTheRelease();
    void theMediaInfoTabIsAnAdvancedControl();
    void theMediaInfoTabOfACompleteRelease();
    void mediaInfoIsAskedOnlyWhileShown();
    void mediaInfoShowsEveryTrack();
};

void tst_UsenetDetailsDialog::everyNzbFileBecomesARow()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    dlg.applyDetails(details({
        file(QStringLiteral("rel.part01.rar"), 50000000, 100, 512, 512, 0, false,
             QStringLiteral("foo@bar.net"), {QStringLiteral("alt.binaries.x")}),
        file(QStringLiteral("rel.part02.rar"), 50000000, 64, 328, 512, 0, false,
             QStringLiteral("foo@bar.net"), {QStringLiteral("alt.binaries.x")}),
    }, 98, true));

    auto* tree = dlg.findChild<QTreeWidget*>();
    QVERIFY(tree);
    QCOMPARE(tree->topLevelItemCount(), 2);

    // The articles cell is the one the queue list cannot show at all, and is the
    // reason this dialog exists.
    bool found = false;
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        if (tree->topLevelItem(i)->text(UsenetDetailsDialog::ColName)
            == QStringLiteral("rel.part02.rar")) {
            QCOMPARE(tree->topLevelItem(i)->text(UsenetDetailsDialog::ColArticles),
                     QStringLiteral("328/512"));
            found = true;
        }
    }
    QVERIFY(found);
}

void tst_UsenetDetailsDialog::anUnassessedHealthNeverRendersAsAHundredPercent()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    // -1 is the daemon's "nobody asked". Rendering it as a percentage — any
    // percentage — states a fact the daemon explicitly declined to state.
    dlg.applyDetails(details({
        file(QStringLiteral("a.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
    }, -1));

    QLabel* health = headerValue(&dlg, "valueHealth");
    QVERIFY(health);
    QCOMPARE(health->text(), QStringLiteral("—"));

    dlg.applyDetails(details({
        file(QStringLiteral("a.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
    }, 100, true));
    QCOMPARE(health->text(), QStringLiteral("100%"));
}

void tst_UsenetDetailsDialog::aReleaseWideFactSaysSoWhenTheFilesDisagree()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    // One poster across every file is the normal case and shows as itself.
    dlg.applyDetails(details({
        file(QStringLiteral("a.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("one@example.com"), {QStringLiteral("alt.binaries.x")}),
        file(QStringLiteral("b.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("one@example.com"), {QStringLiteral("alt.binaries.x")}),
    }, -1));

    QLabel* poster = headerValue(&dlg, "valuePoster");
    QVERIFY(poster);
    QCOMPARE(poster->text(), QStringLiteral("one@example.com"));

    // Two posters must not silently become one: naming the first alone is a
    // claim about the second file that nothing supports.
    dlg.applyDetails(details({
        file(QStringLiteral("a.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("one@example.com"), {QStringLiteral("alt.binaries.x")}),
        file(QStringLiteral("b.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("two@example.com"), {QStringLiteral("alt.binaries.y")}),
    }, -1));

    QVERIFY(poster->text().startsWith(QStringLiteral("one@example.com")));
    QVERIFY2(poster->text() != QStringLiteral("one@example.com"),
             "a disagreement between files was reported as a single poster");
}

void tst_UsenetDetailsDialog::sizeAndArticleColumnsSortByMagnitudeNotByText()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    // 9 MB sorts above 10 MB on the formatted text and below it on the bytes.
    dlg.applyDetails(details({
        file(QStringLiteral("big.bin"), 10LL * 1024 * 1024, 0, 90, 100, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
        file(QStringLiteral("small.bin"), 9LL * 1024 * 1024, 0, 9, 100, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
    }, -1));

    auto* tree = dlg.findChild<QTreeWidget*>();
    QVERIFY(tree);
    tree->sortByColumn(UsenetDetailsDialog::ColSize, Qt::AscendingOrder);

    QCOMPARE(tree->topLevelItem(0)->text(UsenetDetailsDialog::ColName),
             QStringLiteral("small.bin"));
    QCOMPARE(tree->topLevelItem(1)->text(UsenetDetailsDialog::ColName),
             QStringLiteral("big.bin"));
}

void tst_UsenetDetailsDialog::theNameColumnStillSortsAsAName()
{
    // The Name cell carries the published path under Qt::UserRole for the
    // double-click handler. A comparator reading Qt::UserRole would compare two
    // paths as numbers — 0 against 0 — so every pair looks equal and the column
    // stops sorting altogether. That is why the sort key lives under its own
    // role; this is the case that noticed.
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    dlg.applyDetails(details({
        file(QStringLiteral("zulu.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
        file(QStringLiteral("alpha.bin"), 1000, 0, 0, 10, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
    }, -1));

    auto* tree = dlg.findChild<QTreeWidget*>();
    QVERIFY(tree);

    tree->sortByColumn(UsenetDetailsDialog::ColName, Qt::AscendingOrder);
    QCOMPARE(tree->topLevelItem(0)->text(UsenetDetailsDialog::ColName),
             QStringLiteral("alpha.bin"));

    tree->sortByColumn(UsenetDetailsDialog::ColName, Qt::DescendingOrder);
    QCOMPARE(tree->topLevelItem(0)->text(UsenetDetailsDialog::ColName),
             QStringLiteral("zulu.bin"));
}

void tst_UsenetDetailsDialog::recoveryVolumesAreListedButGreyed()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    dlg.applyDetails(details({
        file(QStringLiteral("rel.part01.rar"), 50000000, 100, 512, 512, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
        file(QStringLiteral("rel.vol000+01.par2"), 1200000, 0, 0, 14, 0, true,
             QStringLiteral("p"), {QStringLiteral("g")}),
    }, -1));

    auto* tree = dlg.findChild<QTreeWidget*>();
    QVERIFY(tree);
    QCOMPARE(tree->topLevelItemCount(), 2);

    const QBrush grey = dlg.palette().brush(QPalette::Disabled, QPalette::Text);
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = tree->topLevelItem(i);
        const bool isPar2 =
            item->text(UsenetDetailsDialog::ColName).endsWith(QStringLiteral(".par2"));
        if (isPar2) {
            QCOMPARE(item->foreground(UsenetDetailsDialog::ColName).color(), grey.color());
        } else {
            // A payload row carries no explicit brush at all, so it follows the
            // theme rather than being painted a colour that happens to match it.
            QCOMPARE(item->foreground(UsenetDetailsDialog::ColName), QBrush());
        }
    }
}

void tst_UsenetDetailsDialog::aSkippedFileIsUncheckedAndPar2HasNoBoxToClear()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());

    QCborMap sample = file(QStringLiteral("sample.mkv"), 1000, 0, 0, 10, 0, false,
                           QStringLiteral("p"), {QStringLiteral("g")});
    sample.insert(QStringLiteral("skipped"), true);
    sample.insert(QStringLiteral("state"), 4);
    const QCborArray files{
        file(QStringLiteral("rel.part01.rar"), 50000000, 40, 200, 512, 0, false,
             QStringLiteral("p"), {QStringLiteral("g")}),
        sample,
        file(QStringLiteral("rel.par2"), 20000, 0, 0, 1, 0, true,
             QStringLiteral("p"), {QStringLiteral("g")}),
    };
    dlg.applyDetails(details(files, -1));

    auto* tree = dlg.findChild<QTreeWidget*>();
    QVERIFY(tree);
    const auto row = [tree](const QString& name) {
        const auto found = tree->findItems(name, Qt::MatchExactly, UsenetDetailsDialog::ColName);
        return found.isEmpty() ? nullptr : found.first();
    };
    QVERIFY(row(QStringLiteral("rel.part01.rar")) && row(QStringLiteral("sample.mkv"))
            && row(QStringLiteral("rel.par2")));

    QCOMPARE(row(QStringLiteral("rel.part01.rar"))->checkState(UsenetDetailsDialog::ColName),
             Qt::Checked);
    QVERIFY(row(QStringLiteral("rel.part01.rar"))->flags() & Qt::ItemIsUserCheckable);
    QCOMPARE(row(QStringLiteral("sample.mkv"))->checkState(UsenetDetailsDialog::ColName),
             Qt::Unchecked);
    QCOMPARE(row(QStringLiteral("sample.mkv"))->text(UsenetDetailsDialog::ColStatus),
             QStringLiteral("Skipped"));
    // The queue fetches PAR2 files when a repair needs them; a box there would
    // promise a choice the queue does not offer.
    QVERIFY(!(row(QStringLiteral("rel.par2"))->flags() & Qt::ItemIsUserCheckable));

    // Past the point of choosing, nothing is editable.
    QCborMap complete = details(files, -1);
    complete.insert(QStringLiteral("status"), 3);
    dlg.applyDetails(complete);
    QVERIFY(!(row(QStringLiteral("rel.part01.rar"))->flags() & Qt::ItemIsUserCheckable));
}

void tst_UsenetDetailsDialog::aRarSetIsListedVolumeByVolume()
{
    QTemporaryDir dir;
    const QList<QByteArray> data = eMule::testing::rar::makeStoredRarSet(
        {{"intro.nfo", QByteArray(500, 'N')}, {"feature.mkv", QByteArray(9000, 'x')}, {"end.txt", QByteArray(50, 'e')}},
        3000);
    QVERIFY(data.size() >= 3);
    QList<ArchivePreviewPanel::Volume> volumes;
    for (qsizetype i = 0; i < data.size(); ++i) {
        const QString path = dir.filePath(QStringLiteral("r.part%1.rar").arg(i + 1));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(data.at(i)) == data.at(i).size());
        volumes.append({path, data.at(i).size(), {}});
    }
    auto out = ArchivePreviewPanel::scanVolumes(volumes, false, true);
    QCOMPARE(out.typeName, QStringLiteral("RAR"));
    QCOMPARE(out.rows.size(), 3);   // one row for the file that spans the volumes
    QCOMPARE(out.rows.at(1).name, QStringLiteral("feature.mkv"));
    QCOMPARE(out.rows.at(1).size, quint64(9000));
    QVERIFY(out.rows.at(1).complete);
    QVERIFY(!out.rows.at(1).attributes.contains(u'>'));
    QVERIFY(!out.needsData);

    // a volume in the middle not here: still listed, and marked
    volumes[1] = {QString(), data.at(1).size(), {}};
    out = ArchivePreviewPanel::scanVolumes(volumes, false, true);
    QCOMPARE(out.rows.size(), 3);
    QVERIFY(out.rows.at(0).complete);
    QVERIFY(!out.rows.at(1).complete);
    QVERIFY(out.rows.at(2).complete);

    // nothing here yet
    for (auto& v : volumes)
        v.path.clear();
    out = ArchivePreviewPanel::scanVolumes(volumes, false, false);
    QVERIFY(out.rows.isEmpty());
    QVERIFY(out.needsData);
}

void tst_UsenetDetailsDialog::aSplitArchiveIsListedAcrossItsMissingPieces()
{
    // a.txt and b.bin, the list in a packed header at the end
    const QByteArray seven = QByteArray::fromHex(
        "377abcaf271c0003e39c5989b80000000000000021000000000000002386064d00341949ee8de91188c6d4879dadaefba4493ca88e5e456e"
        "b71e32d754f720d8e9b69c8c08509f3cb1773f1537a7516429092e4338592d0d5796528824248f56d7bffff8bf00000000813307ae0fd24d"
        "4ebd40c090d343c4e1f9e8b20059293683f054b42ce28e24724ec20ea1a0afa5cd133cb497ce483a9d6039f75176314e9e5a313a2e0f0d09"
        "427ef09af0f1e22dd923aa7b83c57b5968184e1e49685722cf0a2c650e35cd1d61f78b4a43f0b644219ef3fffa3380001706470109710007"
        "0b01000123030101055d000080000c80920a019be078b30000");
    QCOMPARE(seven.size(), 249);
    QTemporaryDir dir;
    QList<ArchivePreviewPanel::Volume> volumes;
    const qint64 cuts[] = {0, 40, 90, seven.size()};
    for (int i = 0; i < 3; ++i) {
        const QByteArray piece = seven.mid(cuts[i], cuts[i + 1] - cuts[i]);
        const QString path = dir.filePath(QStringLiteral("s.7z.00%1").arg(i + 1));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(piece) == piece.size());
        volumes.append({path, piece.size(), {}});
    }
    auto out = ArchivePreviewPanel::scanVolumes(volumes, true, false);
    QCOMPARE(out.rows.size(), 2);
    QCOMPARE(out.rows.at(0).name, QStringLiteral("a.txt"));

    volumes[1].path.clear();   // packed data only
    out = ArchivePreviewPanel::scanVolumes(volumes, true, false);
    QCOMPARE(out.rows.size(), 2);
    QVERIFY(!out.needsData);

    volumes[2].gapPairs = {0, volumes.at(2).size - 1};   // the list itself
    volumes[2].path.clear();
    out = ArchivePreviewPanel::scanVolumes(volumes, true, false);
    QVERIFY(out.rows.isEmpty());
    QVERIFY(out.needsData);
}

void tst_UsenetDetailsDialog::theArchivePreviewTabFollowsTheRelease()
{
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());
    QCborMap d = details({file(QStringLiteral("a.mkv"), 10, 0, 0, 1, 0, false, QStringLiteral("p"), {})}, -1);
    dlg.applyDetails(d);
    QCOMPARE(dlg.tabs()->count(), 1);
    d.insert(QStringLiteral("archives"),
             QCborArray{QCborMap{{QStringLiteral("index"), 4}, {QStringLiteral("name"), QStringLiteral("x.rar")}},
                        QCborMap{{QStringLiteral("index"), 9}, {QStringLiteral("name"), QStringLiteral("y.7z")}}});
    dlg.applyDetails(d);
    QCOMPARE(dlg.tabs()->count(), 2);
    dlg.showArchivePreview(9);
    QCOMPARE(dlg.tabs()->currentWidget(), dlg.previewPage());
    dlg.applyDetails(d);   // a poll keeps the choice
    QCOMPARE(dlg.previewPage()->files()->currentData().toInt(), 9);

    QSignalSpy scanned(dlg.previewPage()->panel(), &ArchivePreviewPanel::scanFinished);
    dlg.previewPage()->setPreview({{QStringLiteral("index"), 9},
                                   {QStringLiteral("name"), QStringLiteral("y.7z")},
                                   {QStringLiteral("joined"), true},
                                   {QStringLiteral("waiting"), true},
                                   {QStringLiteral("volumes"),
                                    QCborArray{QCborMap{{QStringLiteral("path"), QString()}, {QStringLiteral("size"), 0}}}}});
    QTRY_COMPARE(scanned.count(), 1);
    QVERIFY(dlg.previewPage()->panel()->needsData());
}

void tst_UsenetDetailsDialog::theMediaInfoTabIsAnAdvancedControl()
{
    const auto off = qScopeGuard([] { thePrefs.setShowExtControls(false); });
    const auto indexed = [](QCborMap f, int index, bool previewable = false) {
        f.insert(QStringLiteral("index"), index);
        f.insert(QStringLiteral("previewable"), previewable);
        return f;
    };
    QCborMap d = details({indexed(file(QStringLiteral("sample.mkv"), 10, 0, 0, 1, 0, false, {}, {}), 0),
                          indexed(file(QStringLiteral("film.mkv"), 900, 0, 0, 1, 0, false, {}, {}), 1),
                          indexed(file(QStringLiteral("x.rar"), 500, 0, 0, 1, 0, false, {}, {}), 2, true),
                          indexed(file(QStringLiteral("read.nfo"), 5, 0, 0, 1, 0, false, {}, {}), 3)}, -1);
    d.insert(QStringLiteral("archives"),
             QCborArray{QCborMap{{QStringLiteral("index"), 2}, {QStringLiteral("name"), QStringLiteral("x.rar")}}});

    thePrefs.setShowExtControls(false);
    UsenetDetailsDialog plain(nullptr, QStringLiteral("item"), QString());
    plain.applyDetails(d);
    QCOMPARE(plain.tabs()->indexOf(plain.mediaPage()), -1);

    thePrefs.setShowExtControls(true);
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());
    dlg.applyDetails(d);
    QVERIFY(dlg.tabs()->indexOf(dlg.mediaPage()) > 0);
    QComboBox* files = dlg.mediaPage()->files();
    QCOMPARE(files->count(), 3);
    QCOMPARE(files->currentData().toInt(), 1);   // the largest
    files->setCurrentIndex(0);
    dlg.applyDetails(d);   // a poll keeps the choice
    QCOMPARE(files->currentData().toInt(), 0);
}

void tst_UsenetDetailsDialog::theMediaInfoTabOfACompleteRelease()
{
    const auto off = qScopeGuard([] { thePrefs.setShowExtControls(false); });
    thePrefs.setShowExtControls(true);
    QCborMap d = details({file(QStringLiteral("x.rar"), 500, 100, 1, 1, 0, false, {}, {})}, 100);
    d.insert(QStringLiteral("status"), int(UsenetRowStatus::Complete));
    d.insert(QStringLiteral("publishedFiles"),
             QCborArray{QCborMap{{QStringLiteral("name"), QStringLiteral("read.nfo")}, {QStringLiteral("size"), 9999}},
                        QCborMap{{QStringLiteral("name"), QStringLiteral("film.mkv")}, {QStringLiteral("size"), 900}},
                        QCborMap{{QStringLiteral("name"), QStringLiteral("sample.mkv")}, {QStringLiteral("size"), 10}}});
    UsenetDetailsDialog dlg(nullptr, QStringLiteral("item"), QString());
    dlg.applyDetails(d);
    QCOMPARE(dlg.mediaPage()->files()->count(), 1);
    QCOMPARE(dlg.mediaPage()->files()->currentText(), QStringLiteral("film.mkv"));
    QCOMPARE(dlg.mediaPage()->files()->currentData().toInt(), -1);   // the core takes the largest
}

void tst_UsenetDetailsDialog::mediaInfoIsAskedOnlyWhileShown()
{
    using Ipc::IpcMsgType;
    testing::MockCore core;
    QVERIFY(core.listen());
    QString status = QStringLiteral("insufficientData");
    int refuse = 0;
    core.onRequest = [&](const Ipc::IpcMessage& msg) {
        if (msg.type() != IpcMsgType::GetMediaInfo)
            return;
        if (refuse != 0)
            core.push(Ipc::IpcMessage::makeError(msg.seqId(), refuse, QStringLiteral("Packed")));
        else
            core.reply(msg, QCborMap{{QStringLiteral("status"), status}, {QStringLiteral("waiting"), true}});
    };
    IpcClient ipc;
    ipc.connectToDaemon(QHostAddress(QHostAddress::LocalHost), core.port());
    QTRY_VERIFY(ipc.isConnected());

    const auto says = [](QWidget* w, const QString& text) {
        const auto labels = w->findChildren<QLabel*>();
        return std::ranges::any_of(labels, [&](QLabel* l) { return l->isVisible() && l->text() == text; });
    };
    MediaInfoPage page(&ipc, QStringLiteral("torrent"));
    page.setSubject(QStringLiteral("bt:1"));
    page.setFiles({{QStringLiteral("a.mkv"), 4}, {QStringLiteral("b.mkv"), 7}}, 7);
    QTest::qWait(50);
    QCOMPARE(core.count(IpcMsgType::GetMediaInfo), 0);   // hidden: nothing is fetched for it

    page.show();
    QTRY_VERIFY(says(&page, QStringLiteral("Waiting for the start of the file...")));
    const auto asked = core.last(IpcMsgType::GetMediaInfo);
    QCOMPARE(asked.fieldString(0), QStringLiteral("torrent"));
    QCOMPARE(asked.fieldString(1), QStringLiteral("bt:1"));
    QCOMPARE(asked.fieldInt(2), 7);
    QVERIFY(asked.fieldBool(3));

    status = QStringLiteral("noMedia");   // asked again by itself
    QTRY_VERIFY_WITH_TIMEOUT(says(&page, QStringLiteral("No media information available.")), 6000);
    const int final = core.count(IpcMsgType::GetMediaInfo);
    page.hide();
    page.show();
    QTest::qWait(50);
    QCOMPARE(core.count(IpcMsgType::GetMediaInfo), final);   // answered for good

    refuse = 406;   // the core's own reason
    page.files()->setCurrentIndex(0);
    QTRY_VERIFY(says(&page, QStringLiteral("Packed")));
    QCOMPARE(core.last(IpcMsgType::GetMediaInfo).fieldInt(2), 4);
}

void tst_UsenetDetailsDialog::mediaInfoShowsEveryTrack()
{
    MediaInfoDialog* dlg = new MediaInfoDialog(nullptr, QStringLiteral("hoster"), QStringLiteral("5"), QStringLiteral("film.mkv"));
    const auto gone = qScopeGuard([dlg] { delete dlg; });
    const auto track = [](const QString& language, const QString& name) {
        return QCborMap{{QStringLiteral("codec"), QStringLiteral("ac3")}, {QStringLiteral("language"), language},
                        {QStringLiteral("name"), name}, {QStringLiteral("channels"), 6},
                        {QStringLiteral("sampleRate"), 48000}, {QStringLiteral("bitrate"), 448}};
    };
    QCborArray subtitles;
    for (int i = 0; i < 30; ++i)
        subtitles.append(QCborMap{{QStringLiteral("language"), QStringLiteral("spa")}, {QStringLiteral("codec"), QStringLiteral("subrip")},
                                  {QStringLiteral("name"), QStringLiteral("Subtitle %1").arg(i)}});
    dlg->show();
    dlg->page()->apply({{QStringLiteral("status"), QStringLiteral("ok")}, {QStringLiteral("format"), QStringLiteral("Matroska")},
                        {QStringLiteral("length"), 3725},
                        {QStringLiteral("video"), QCborArray{QCborMap{{QStringLiteral("codec"), QStringLiteral("H.264")},
                            {QStringLiteral("width"), 1920}, {QStringLiteral("height"), 1080}, {QStringLiteral("frameRate"), 24},
                            {QStringLiteral("aspectRatio"), 1.778}, {QStringLiteral("bitrate"), 8000}}}},
                        {QStringLiteral("audio"), QCborArray{track(QStringLiteral("spa"), QStringLiteral("Castellano")),
                                                              track(QStringLiteral("eng"), QStringLiteral("Original"))}},
                        {QStringLiteral("subtitles"), subtitles}});
    QTest::qWait(50);
    QString all;
    for (const QLabel* l : dlg->findChildren<QLabel*>()) {
        all += l->text() + u'\n';
        if (l->isVisible() && l->wordWrap())
            QVERIFY2(l->height() >= l->heightForWidth(l->width()), qPrintable(l->text().left(60)));   // nothing cut off
    }
    for (const char* text : {"Matroska", "1:02:05", "H.264", "8000 Kbit/s", "1920 x 1080", "24.00", "448 Kbit/s", "48.000 kHz",
                             "Spanish \"Castellano\"", "English \"Original\"", "Subtitle 29"})
        QVERIFY2(all.contains(QLatin1StringView(text)), text);
    if (const QString out = qEnvironmentVariable("EMULE_TEST_RENDER"); !out.isEmpty())
        QVERIFY(dlg->grab().save(out));
}

QTEST_MAIN(tst_UsenetDetailsDialog)
#include "tst_UsenetDetailsDialog.moc"
