/// @file tst_SmallScreenDialogs.cpp
/// @brief Every dialog on an 800x600 screen: it has to fit, and shrink to what it needs.
///
/// Issue #36: dialogs sized their minimum from the preferred height, so they opened
/// too tall for a small monitor, could not be shrunk, and showed lots of white space.
/// Runs on an 800x600 offscreen screen set up in main().

#include "dialogs/AddFriendDialog.h"
#include "dialogs/AddSourceDialog.h"
#include "dialogs/BugReportDialog.h"
#include "dialogs/CategoryDialog.h"
#include "dialogs/ClientDetailDialog.h"
#include "dialogs/CollectionCreateDialog.h"
#include "dialogs/CollectionViewDialog.h"
#include "dialogs/CoreConnectDialog.h"
#include "dialogs/FileDetailDialog.h"
#include "dialogs/FirstStartWizard.h"
#include "dialogs/FitDialog.h"
#include "dialogs/ImportDownloadsDialog.h"
#include "dialogs/MetaAccountDialog.h"
#include "dialogs/NetworkInfoDialog.h"
#include "dialogs/NzbFileChooserDialog.h"
#include "dialogs/OptionsDialog.h"
#include "dialogs/PasteTextDialog.h"
#include "dialogs/SearchDetailDialog.h"
#include "dialogs/ToolbarCustomizeDialog.h"
#include "dialogs/TorrentCreatorDialog.h"
#include "dialogs/UsenetArchiveEntryDialog.h"
#include "dialogs/UsenetDetailsDialog.h"
#include "dialogs/VpnPromo.h"
#include "dialogs/WebLinksDialog.h"
#include "app/ToolbarButtons.h"
#include "controls/ContentScrollArea.h"
#include "controls/LogWidget.h"
#include "files/Collection.h"
#include "prefs/DownloadCategory.h"
#include "utils/DialogSizing.h"

#include <QApplication>
#include <QComboBox>
#include <QFontMetrics>
#include <QCborArray>
#include <QCborMap>
#include <QDir>
#include <QFile>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollBar>
#include <QScreen>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>

#include <functional>
#include <memory>

using namespace eMule;

namespace {

constexpr int kScreenWidth  = 800;
constexpr int kScreenHeight = 600;

QCborMap fileDetails()
{
    const QString hash = QStringLiteral("0123456789ABCDEF0123456789ABCDEF");
    return QCborMap{
        {QStringLiteral("fileName"), QStringLiteral("Some.Linux.Distribution-x86_64.iso")},
        {QStringLiteral("hash"), hash},
        {QStringLiteral("fileSize"), 734003200},
        {QStringLiteral("completedSize"), 367001600},
        {QStringLiteral("percentCompleted"), 50.0},
        {QStringLiteral("status"), QStringLiteral("Downloading")},
        {QStringLiteral("fileType"), QStringLiteral("Iso")},
        {QStringLiteral("ed2kLink"),
         QStringLiteral("ed2k://|file|Some.Linux.Distribution-x86_64.iso|734003200|%1|/")
             .arg(hash)}};
}

QCborMap clientDetails()
{
    return QCborMap{{QStringLiteral("userName"), QStringLiteral("http://emule-project.net")},
                    {QStringLiteral("userHash"), QStringLiteral("0123456789ABCDEF0123456789ABCDEF")},
                    {QStringLiteral("software"), QStringLiteral("eMule v0.50a")},
                    {QStringLiteral("ip"), QStringLiteral("192.0.2.10")},
                    {QStringLiteral("port"), 4662}};
}

/// PasteTextDialog is abstract; the subclasses only differ in what Accept does.
class PasteText : public PasteTextDialog {
public:
    explicit PasteText(const Chrome& chrome) : PasteTextDialog(chrome) {}
    using PasteTextDialog::queueCategory;

protected:
    void onAccepted() override {}
};

struct Case {
    const char* name;
    std::function<std::unique_ptr<QWidget>()> make;
};

QList<Case> cases()
{
    QList<Case> list;
    for (int tab = FileDetailDialog::General; tab <= FileDetailDialog::Ed2kLink; ++tab)
        list.append({"FileDetailDialog", [tab] {
                         return std::make_unique<FileDetailDialog>(fileDetails(),
                                                                   FileDetailDialog::Tab(tab));
                     }});
    list.append({"ClientDetailDialog",
                 [] { return std::make_unique<ClientDetailDialog>(clientDetails()); }});
    // an ed3k upload queue row: its own layout; the same peer over eD2K adds a tab
    const auto ed3kRow = [] {
        return QCborMap{
            {QStringLiteral("network"), QStringLiteral("ed3k")},
            {QStringLiteral("userName"), QStringLiteral("bob")},
            {QStringLiteral("nick"), QStringLiteral("bob")},
            {QStringLiteral("software"), QStringLiteral("eMuleQt v0.7.26")},
            {QStringLiteral("helloKnown"), true},
            {QStringLiteral("ed2k"), true},
            {QStringLiteral("cc"), QStringLiteral("de")},
            {QStringLiteral("userHash"), QStringLiteral("ed3k:0123abcd0123abcd0123abcd0123abcd")},
            {QStringLiteral("nodeId"), QStringLiteral("0123abcd0123abcd0123abcd0123abcd")},
            {QStringLiteral("uploadState"), QStringLiteral("Transferring")},
            {QStringLiteral("uploadFileName"), QStringLiteral("film.mkv")},
            {QStringLiteral("sentTotal"), qint64(12) << 20},
            {QStringLiteral("receivedTotal"), qint64(30) << 20}};
    };
    list.append({"ClientDetailDialog (ed3k)", [ed3kRow] { return std::make_unique<ClientDetailDialog>(ed3kRow()); }});
    list.append({"ClientDetailDialog (ed3k + eD2K)", [ed3kRow] {
                     QCborMap d = ed3kRow();
                     d.insert(QStringLiteral("ed2kClient"), clientDetails());
                     return std::make_unique<ClientDetailDialog>(d);
                 }});
    // an ed3k download source only (not in our upload queue)
    list.append({"ClientDetailDialog (ed3k source)", [ed3kRow] {
                     QCborMap d = ed3kRow();
                     d.remove(QStringLiteral("uploadState"));
                     d.remove(QStringLiteral("uploadFileName"));
                     d.insert(QStringLiteral("source"), QCborMap{
                         {QStringLiteral("fileName"), QStringLiteral("album.flac")},
                         {QStringLiteral("state"), QStringLiteral("Downloading")},
                         {QStringLiteral("haveKnown"), true},
                         {QStringLiteral("parts"), 12},
                         {QStringLiteral("availParts"), 9}});
                     return std::make_unique<ClientDetailDialog>(d);
                 }});
    list.append({"SearchDetailDialog",
                 [] { return std::make_unique<SearchDetailDialog>(fileDetails()); }});
    list.append({"AddFriendDialog", [] { return std::make_unique<AddFriendDialog>(); }});
    list.append({"AddSourceDialog",
                 [] { return std::make_unique<AddSourceDialog>(QStringLiteral("file.iso")); }});
    list.append({"CategoryDialog", [] {
                     return std::make_unique<CategoryDialog>(DownloadCategory{},
                                                             QStringLiteral("/tmp/incoming"));
                 }});
    list.append({"CoreConnectDialog", [] { return std::make_unique<CoreConnectDialog>(); }});
    list.append({"CollectionViewDialog",
                 [] { return std::make_unique<CollectionViewDialog>(Collection{}); }});
    list.append({"CollectionCreateDialog",
                 [] { return std::make_unique<CollectionCreateDialog>(nullptr); }});
    list.append({"ImportDownloadsDialog",
                 [] { return std::make_unique<ImportDownloadsDialog>(nullptr); }});
    list.append({"NetworkInfoDialog",
                 [] { return std::make_unique<NetworkInfoDialog>(nullptr); }});
    list.append({"NzbFileChooserDialog", [] {
                     return std::make_unique<NzbFileChooserDialog>(
                         nullptr, QStringList{QStringLiteral("/tmp/a.nzb")},
                         QHash<QString, QList<int>>{});
                 }});
    list.append({"PasteTextDialog", [] {
                     PasteTextDialog::Chrome chrome;
                     chrome.title = QStringLiteral("Paste");
                     chrome.label = QStringLiteral("Links:");
                     return std::make_unique<PasteText>(chrome);
                 }});
    list.append({"UsenetArchiveEntryDialog", [] {
                     return std::make_unique<UsenetArchiveEntryDialog>(
                         nullptr, QStringLiteral("item"), 0);
                 }});
    list.append({"UsenetDetailsDialog", [] {
                     return std::make_unique<UsenetDetailsDialog>(nullptr, QStringLiteral("item"),
                                                                  QString{});
                 }});
    list.append({"WebLinksDialog", [] {
                     return std::make_unique<WebLinksDialog>(QStringLiteral("row"), QCborMap{},
                                                             QByteArray{},
                                                             QStringLiteral("file.iso"), nullptr);
                 }});
    list.append({"BugReportDialog", [] {
                     static LogWidget log;
                     return std::make_unique<BugReportDialog>(&log);
                 }});
    list.append({"TorrentCreatorDialog", [] {
                     return std::make_unique<TorrentCreatorDialog>(nullptr, QStringLiteral("/tmp/film.mkv"),
                                                                   QStringList{});
                 }});
    list.append({"ToolbarCustomizeDialog",
                 [] { return std::make_unique<ToolbarCustomizeDialog>(QList<ToolbarButtonId>{}); }});
    list.append({"MetaAccountDialog", [] {
                     return std::make_unique<MetaAccountDialog>(nullptr, QCborMap{},
                                                                MetaAccountDialog::Purpose::Manage);
                 }});
    list.append({"FirstStartWizard", [] { return std::make_unique<FirstStartWizard>(nullptr); }});
    list.append({"OptionsDialog", [] { return std::make_unique<OptionsDialog>(nullptr, nullptr); }});
    return list;
}

} // namespace

class TestSmallScreenDialogs : public QObject {
    Q_OBJECT

private slots:
    void aCollectionFileFromDiskOpensInTheViewer();
    void everyDialogFits();
    void everyDialogShrinks();
    void fitDialogWraps();
    void clientDetailsShrink();
    void vpnPromoLinks();
    void pasteNewCategory();
};

struct Wrapped {
    ContentScrollArea* area = nullptr;   ///< the content
    ContentScrollArea* row = nullptr;    ///< the pinned button row
};

/// FitDialog's two scroll areas
Wrapped wrappedOf(const QWidget* dlg)
{
    Wrapped w;
    const QLayout* layout = dlg->layout();
    if (layout && layout->count() > 0)
        w.area = qobject_cast<ContentScrollArea*>(layout->itemAt(0)->widget());
    if (layout && layout->count() > 1)
        w.row = qobject_cast<ContentScrollArea*>(layout->itemAt(1)->widget());
    return w;
}

/// Issue #271: no dialog is locked to a size, its buttons stay reachable, and scroll bars
/// come only where the content cannot give way any more.
void TestSmallScreenDialogs::everyDialogShrinks()
{
    const QFontMetrics fm(QApplication::font());
    if (fm.horizontalAdvance(u'i') == fm.horizontalAdvance(u'W'))
        QSKIP("offscreen platform without real fonts");

    for (const Case& c : cases()) {
        auto dlg = c.make();
        QVERIFY2(qobject_cast<FitDialog*>(dlg.get()), c.name);
        dlg->show();
        QVERIFY(QTest::qWaitForWindowExposed(dlg.get()));
        QTest::qWait(10);

        const Wrapped w = wrappedOf(dlg.get());
        QVERIFY2(w.area && w.area->isWholeWindow(), c.name);
        if (QByteArrayView(c.name) == "ToolbarCustomizeDialog") {
            QVERIFY(!w.row);   // MFC's button column at the right: scrolls with the lists
            continue;
        }
        QVERIFY2(w.row, c.name);
        const QSize budget = DialogSizing::screenBudget(dlg.get());
        const auto state = [&] {
            return QStringLiteral("%1: size %2x%3, min %4x%5, content %6x%7 in %8x%9, row %10 of %11, hint %12")
                .arg(QLatin1StringView(c.name)).arg(dlg->width()).arg(dlg->height())
                .arg(dlg->minimumSizeHint().width()).arg(dlg->minimumSizeHint().height())
                .arg(w.area->widget()->width()).arg(w.area->widget()->height())
                .arg(w.area->viewport()->width()).arg(w.area->viewport()->height())
                .arg(w.row->viewport()->height()).arg(w.row->height()).arg(w.row->widget()->sizeHint().height());
        };
        // opened: bars only where the screen is full
        QVERIFY2(!w.area->verticalScrollBar()->isVisible() || dlg->height() >= budget.height(), qPrintable(state()));
        QVERIFY2(!w.area->horizontalScrollBar()->isVisible() || dlg->width() >= budget.width(), qPrintable(state()));
        QVERIFY2(!w.row->horizontalScrollBar()->isVisible(), qPrintable(state()));

        for (const QSize& size : {QSize(400, 300), QSize(240, 180), QSize(1, 1)}) {
            dlg->resize(size);
            QTest::qWait(10);
            QVERIFY2(dlg->width() <= std::max(size.width(), 200) && dlg->height() <= std::max(size.height(), 180),
                     qPrintable(state()));
            // the content is not squeezed under its minimum, the buttons are on screen
            const QSize need = w.area->widget()->minimumSizeHint();
            QVERIFY2(w.area->widget()->width() >= need.width() && w.area->widget()->height() >= need.height(),
                     qPrintable(state()));
            QVERIFY2(w.row->geometry().bottom() <= dlg->rect().bottom() && w.row->y() >= 0, qPrintable(state()));
            QVERIFY2(w.row->viewport()->height() >= w.row->widget()->minimumSizeHint().height(), qPrintable(state()));
        }
    }
}

/// The wrapper on dialogs built inline: each kind of top layout, the focus set in the
/// constructor, and content that grows later.
void TestSmallScreenDialogs::fitDialogWraps()
{
    for (const int kind : {0, 1, 2}) {
        FitDialog dlg;
        auto* edit = new QLineEdit(&dlg);
        auto* text = new QPlainTextEdit(&dlg);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        QVBoxLayout* box = nullptr;
        if (kind == 0) {
            box = new QVBoxLayout(&dlg);
            box->addWidget(text);
            box->addWidget(edit);
            box->addWidget(buttons);
        } else if (kind == 1) {
            auto* form = new QFormLayout(&dlg);
            form->addRow(QStringLiteral("Text:"), text);
            form->addRow(QStringLiteral("Line:"), edit);
            form->addRow(buttons);
        } else {
            auto* grid = new QGridLayout(&dlg);
            grid->addWidget(text, 0, 0);
            grid->addWidget(edit, 1, 0);
            grid->addWidget(buttons, 2, 0);
        }
        edit->setFocus();
        dlg.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dlg));
        QTest::qWait(10);

        const Wrapped w = wrappedOf(&dlg);
        QVERIFY(w.area && w.row);
        QVERIFY(w.row->isAncestorOf(buttons));
        QVERIFY(w.area->isAncestorOf(edit));
        QVERIFY(buttons->isVisible() && text->isVisible());
        QCOMPARE(dlg.focusWidget(), edit);
        QVERIFY(buttons->button(QDialogButtonBox::Ok)->isDefault());

        // the text box gives way first, then the content scrolls
        dlg.resize(dlg.width(), dlg.height() - 60);
        QTest::qWait(10);
        QVERIFY(!w.area->verticalScrollBar()->isVisible());
        dlg.resize(dlg.width(), 90);
        QTest::qWait(10);
        QVERIFY(w.area->verticalScrollBar()->isVisible());

        if (!box)
            continue;
        // made small by the user: stays so when the content grows
        const int small = dlg.height();
        auto* more = new QLabel(&dlg);
        more->setMinimumHeight(40);
        box->insertWidget(0, more);
        more->show();
        QTest::qWait(10);
        QCOMPARE(dlg.height(), small);
        // unscrolled: grows along
        dlg.resize(dlg.width(), 300);
        QTest::qWait(10);
        QVERIFY(!w.area->verticalScrollBar()->isVisible());
        more->setMinimumHeight(250);
        QTest::qWait(20);
        QVERIFY(dlg.height() > 300);
        QVERIFY(!w.area->verticalScrollBar()->isVisible());
        // but not past the screen
        more->setMinimumHeight(2000);
        QTest::qWait(20);
        QVERIFY(dlg.height() <= DialogSizing::screenBudget(&dlg).height());
        QVERIFY(w.area->verticalScrollBar()->isVisible());
    }
}

/// Per dialog, on an 800x600 screen:
/// - its layout minimum fits: nothing is cut off at the smallest size
/// - minimum and default size fit the screen
/// - a resizable one is not pinned at the full screen height
/// - no hand-picked floor far above what the content needs (the white space)
void TestSmallScreenDialogs::everyDialogFits()
{
    // offscreen without a font database (Windows) draws every glyph as a 12 px box:
    // text twice its real width, nothing here can be measured
    const QFontMetrics fm(QApplication::font());
    if (fm.horizontalAdvance(u'i') == fm.horizontalAdvance(u'W'))
        QSKIP("offscreen platform without real fonts");

    const QRect avail = QGuiApplication::primaryScreen()->availableGeometry();
    QCOMPARE(avail.height(), kScreenHeight);
    const QSize budget(avail.width() - 40, avail.height() - 60);   // DialogSizing's

    for (const Case& c : cases()) {
        auto dlg = c.make();
        dlg->show();
        QVERIFY(QTest::qWaitForWindowExposed(dlg.get()));
        QTest::qWait(10);   // the deferred re-fit

        QLayout*    layout    = dlg->layout();
        const QSize layoutMin = layout->totalMinimumSize();
        const int   need      = DialogSizing::neededHeight(layout, dlg->width());
        // the minimum height is fitted at the minimum width, where wrapped text needs more
        const int   needAtMin = DialogSizing::neededHeight(layout, dlg->minimumWidth());
        const bool  resizable = dlg->minimumSize() != dlg->maximumSize();
        const QString where =
            QStringLiteral("%1: min %2x%3, size %4x%5, layout min %6x%7, needs %8 (%9 at min width)")
                .arg(QLatin1StringView(c.name))
                .arg(dlg->minimumWidth()).arg(dlg->minimumHeight())
                .arg(dlg->width()).arg(dlg->height())
                .arg(layoutMin.width()).arg(layoutMin.height())
                .arg(need).arg(needAtMin);

        QVERIFY2(layoutMin.height() <= budget.height(), qPrintable(where));
        QVERIFY2(layoutMin.width() <= budget.width(), qPrintable(where));
        QVERIFY2(dlg->minimumHeight() <= budget.height(), qPrintable(where));
        QVERIFY2(dlg->minimumWidth() <= budget.width(), qPrintable(where));
        QVERIFY2(dlg->height() <= budget.height(), qPrintable(where));
        QVERIFY2(dlg->width() <= budget.width(), qPrintable(where));
        if (resizable)
            QVERIFY2(dlg->minimumHeight() < budget.height(), qPrintable(where));

        int cap = std::max(layoutMin.height(), budget.height() * 3 / 4);
        if (needAtMin <= budget.height())
            cap = std::max(cap, needAtMin);
        QVERIFY2(dlg->minimumHeight() <= cap, qPrintable(where));
    }
}

/// Issue #234: Client Details opened at its full height and could not be dragged
/// smaller, also where that height was just short of the screen. Its content scrolls,
/// so the window must shrink well below both the content and the designed width.
void TestSmallScreenDialogs::clientDetailsShrink()
{
    for (const Case& c : cases()) {
        if (!QByteArrayView(c.name).startsWith("ClientDetailDialog"))
            continue;
        auto dlg = c.make();
        dlg->show();
        QVERIFY(QTest::qWaitForWindowExposed(dlg.get()));
        QTest::qWait(10);   // the deferred re-fit

        const QString where = QStringLiteral("%1: min %2x%3, size %4x%5")
                                  .arg(QLatin1StringView(c.name))
                                  .arg(dlg->minimumWidth()).arg(dlg->minimumHeight())
                                  .arg(dlg->width()).arg(dlg->height());
        QVERIFY2(dlg->minimumHeight() <= dlg->height() / 2, qPrintable(where));
        QVERIFY2(dlg->minimumWidth() <= dlg->width() / 2, qPrintable(where));

        // dragged to the minimum: the content scrolls, nothing snaps back
        dlg->resize(dlg->minimumSize());
        QTest::qWait(10);
        QCOMPARE(dlg->size(), dlg->minimumSize());
    }
}

/// The VPN link opens in the browser: in the wizard and under a message box's text.
/// NO_PROMOTIONS builds show none.
void TestSmallScreenDialogs::vpnPromoLinks()
{
    const QString url = QString::fromLatin1(VpnPromo::kUrl);
    QMessageBox box(QMessageBox::Information, QStringLiteral("t"), QStringLiteral("text"));
    VpnPromo::addTo(box, VpnPromo::Pitch::Anonymity);
    FirstStartWizard wizard(nullptr);
    auto* wizardLink = wizard.findChild<QLabel*>(QStringLiteral("vpnPromo"));
    if constexpr (!VpnPromo::kEnabled) {
        QVERIFY(box.informativeText().isEmpty());
        QVERIFY(!wizardLink);
        return;
    }
    QVERIFY(box.informativeText().contains(url));
    auto* info = box.findChild<QLabel*>(QStringLiteral("qt_msgbox_informativelabel"));
    QVERIFY(info);
    QVERIFY(info->openExternalLinks());
    QVERIFY(wizardLink);
    QVERIFY(wizardLink->openExternalLinks());
    QVERIFY(wizardLink->text().contains(url));
}

void TestSmallScreenDialogs::pasteNewCategory()
{
    // "New..." last; cancelled keeps the pick, created selects the new one
    std::function<void(int, const QStringList&)> pending;
    PasteTextDialog::Chrome chrome;
    chrome.queueCategories = {QStringLiteral("All"), QStringLiteral("Movies")};
    chrome.categoryOnly = true;
    chrome.newCategory = [&pending](std::function<void(int, const QStringList&)> done) {
        pending = std::move(done);
    };
    PasteText dlg(chrome);
    auto* box = dlg.findChild<QComboBox*>();
    QVERIFY(box);
    QCOMPARE(box->count(), 3);
    QCOMPARE(box->itemData(2).toInt(), -1);

    box->setCurrentIndex(1);
    emit box->activated(1);
    box->setCurrentIndex(2);
    emit box->activated(2);
    QCOMPARE(box->currentIndex(), 1);   // back while the category dialog is open
    QCOMPARE(dlg.queueCategory(), 1);
    QVERIFY(pending);

    pending(2, {QStringLiteral("All"), QStringLiteral("Movies"), QStringLiteral("Anime")});
    QCOMPARE(box->count(), 4);
    QCOMPARE(box->currentText(), QStringLiteral("Anime"));
    QCOMPARE(dlg.queueCategory(), 2);
}

void TestSmallScreenDialogs::aCollectionFileFromDiskOpensInTheViewer()
{
    // what a double-click in Finder/Explorer ends in
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("My Files.emulecollection"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("ed2k://|file|one.avi|1000|0123456789ABCDEF0123456789ABCDEF|/\n"
               "ed2k://|file|two.avi|2000|FEDCBA9876543210FEDCBA9876543210|/\n");
    file.close();

    QWidget owner;
    CollectionViewDialog::showForPath(nullptr, path, &owner);
    QPointer<CollectionViewDialog> dlg = owner.findChild<CollectionViewDialog*>();
    QVERIFY(dlg);
    QVERIFY(dlg->windowTitle().contains(QStringLiteral("My Files")));
    const auto* tree = dlg->findChild<QTreeWidget*>();
    QVERIFY(tree);
    QCOMPARE(tree->topLevelItemCount(), 2);
    dlg->close();   // deletes itself and its collection
    QTRY_VERIFY(!dlg);
}

int main(int argc, char* argv[])
{
    // An 800x600 screen for the offscreen platform
    QTemporaryDir dir;
    const QString config = dir.filePath(QStringLiteral("screen.json"));
    QFile file(config);
    if (!file.open(QIODevice::WriteOnly))
        return 1;
    file.write(QStringLiteral(R"({"screens":[{"name":"small","x":0,"y":0,"width":%1,"height":%2,)"
                              R"("logicalDpi":96,"logicalBaseDpi":96,"dpr":1}]})")
                   .arg(kScreenWidth).arg(kScreenHeight).toUtf8());
    file.close();
    // Relative: Qt splits the platform spec on ':', so "C:/..." would break on Windows
    qputenv("QT_QPA_PLATFORM", QStringLiteral("offscreen:configfile=%1")
                                   .arg(QDir::current().relativeFilePath(config)).toUtf8());

    QApplication app(argc, argv);
    TestSmallScreenDialogs test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_SmallScreenDialogs.moc"
