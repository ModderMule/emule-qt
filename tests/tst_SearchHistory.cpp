#include "pch.h"
/// @file tst_SearchHistory.cpp
/// @brief Search name box history: Del / Ctrl+Del in the drop-down, context menu, Options reset.

#include "app/AppConfig.h"
#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "app/UiState.h"
#include "controls/CheckComboBox.h"
#include "controls/SearchResultsModel.h"
#include "panels/SearchPanel.h"
#include "prefs/Preferences.h"
#include "search/SearchParams.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/CountryFlags.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QMenu>
#include <QScopeGuard>
#include <QSortFilterProxyModel>
#include <QStringListModel>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QTreeView>

using namespace eMule;

namespace {

QLineEdit* nameEdit(SearchPanel& panel)
{
    for (auto* edit : panel.findChildren<QLineEdit*>())
        if (edit->completer())
            return edit;
    return nullptr;
}

QComboBox* methodCombo(SearchPanel& panel)
{
    for (auto* combo : panel.findChildren<QComboBox*>())
        if (combo->findText(QStringLiteral("Kad Network")) >= 0 || combo->findText(QStringLiteral("Ed2k Server")) >= 0)
            return combo;
    return nullptr;
}

/// SearchType values in the method combo, top to bottom
QList<int> methods(const QComboBox* combo)
{
    QList<int> ids;
    for (int i = 0; i < combo->count(); ++i)
        ids.append(combo->itemData(i).toInt());
    return ids;
}

/// Type @p prefix and wait for the history drop-down.
QAbstractItemView* openPopup(QLineEdit* edit, const QString& prefix)
{
    edit->clear();
    edit->setFocus();
    QTest::keyClicks(edit, prefix);
    QAbstractItemView* popup = edit->completer()->popup();
    if (!QTest::qWaitFor([popup] { return popup->isVisible(); }, 2000))
        return nullptr;
    return popup;
}

/// Pick the context menu entry @p text once the menu is up.
void triggerMenuEntry(const QString& text)
{
    QTimer::singleShot(50, [text] {
        if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget())) {
            for (QAction* a : menu->actions())
                if (a->text().startsWith(text)) {
                    a->trigger();
                    break;
                }
            menu->close();
        }
    });
}

} // namespace

class tst_SearchHistory : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        thePrefs.setUseAutoCompletion(true);
        theUiState.setSearchHistory({QStringLiteral("alpha"), QStringLiteral("alpine"), QStringLiteral("beta")});
    }

    /// Del drops the highlighted suggestion only
    void delRemovesHighlighted()
    {
        SearchPanel panel;
        panel.show();
        QVERIFY(QTest::qWaitForWindowActive(&panel));
        QLineEdit* edit = nameEdit(panel);
        QVERIFY(edit);

        QAbstractItemView* popup = openPopup(edit, QStringLiteral("alp"));
        QVERIFY(popup);
        QCOMPARE(popup->model()->rowCount(), 2);
        popup->setCurrentIndex(popup->model()->index(1, 0));
        const QString removed = popup->currentIndex().data().toString();
        QTest::keyClick(popup, Qt::Key_Delete);

        QStringList expected{QStringLiteral("alpha"), QStringLiteral("alpine"), QStringLiteral("beta")};
        expected.removeAll(removed);
        QCOMPARE(theUiState.searchHistory(), expected);
        QCOMPARE(edit->text(), QStringLiteral("alp"));   // the typed text stays
    }

    /// Ctrl+Del clears the whole history, as in MFC
    void ctrlDelClearsAll()
    {
        SearchPanel panel;
        panel.show();
        QVERIFY(QTest::qWaitForWindowActive(&panel));
        QLineEdit* edit = nameEdit(panel);
        QVERIFY(edit);

        QAbstractItemView* popup = openPopup(edit, QStringLiteral("a"));
        QVERIFY(popup);
        QTest::keyClick(popup, Qt::Key_Delete, Qt::ControlModifier);
        QVERIFY(theUiState.searchHistory().isEmpty());
        QVERIFY(!popup->isVisible());
    }

    /// Options > Reset clears UiState; the box re-reads it on focus
    void resetElsewhereReachesDropDown()
    {
        SearchPanel panel;
        panel.show();
        QVERIFY(QTest::qWaitForWindowActive(&panel));
        QLineEdit* edit = nameEdit(panel);
        QVERIFY(edit);

        theUiState.setSearchHistory({});
        edit->clearFocus();
        edit->setFocus();
        QTRY_VERIFY(edit->hasFocus());
        auto* model = qobject_cast<QStringListModel*>(edit->completer()->model());
        QVERIFY(model);
        QVERIFY(model->stringList().isEmpty());
    }

    /// Context menu: remove the typed entry, then clear the rest
    void contextMenuEntries()
    {
        SearchPanel panel;
        panel.show();
        QVERIFY(QTest::qWaitForWindowActive(&panel));
        QLineEdit* edit = nameEdit(panel);
        QVERIFY(edit);

        edit->setText(QStringLiteral("beta"));
        triggerMenuEntry(QStringLiteral("Remove"));
        emit edit->customContextMenuRequested(QPoint(5, 5));
        QCOMPARE(theUiState.searchHistory(), (QStringList{QStringLiteral("alpha"), QStringLiteral("alpine")}));

        triggerMenuEntry(QStringLiteral("Clear Search History"));
        emit edit->customContextMenuRequested(QPoint(5, 5));
        QVERIFY(theUiState.searchHistory().isEmpty());
    }

    /// Options > Extended: hidden methods leave the combo, whatever the networks do
    void hiddenMethods()
    {
        thePrefs.setEd3kEnabled(false);
        thePrefs.setBtEnabled(true);
        theUiState.setSearchLastMethod(3);
        const auto restore = qScopeGuard([] { theUiState.setHiddenSearchMethods({}); });
        SearchPanel panel;
        QComboBox* combo = methodCombo(panel);
        QVERIFY(combo);
        const QList<int> all{0, 12, 3, 1, 2, 6, 7, 8, 5, 11};
        QCOMPARE(methods(combo), all);
        QCOMPARE(combo->currentData().toInt(), 3);

        // the current one and Kad go: the first left is picked
        theUiState.setHiddenSearchMethods({0, 12, 3, 5, 11});
        panel.applyDisplayOptions();
        QCOMPARE(methods(combo), (QList<int>{1, 2, 6, 7, 8}));
        QCOMPARE(combo->currentData().toInt(), 1);

        // BitTorrent off and on does not bring a hidden one back
        panel.setTorrentSearchVisible(false);
        QCOMPARE(methods(combo), (QList<int>{1, 2, 6, 8}));
        panel.setTorrentSearchVisible(true);
        QCOMPARE(methods(combo), (QList<int>{1, 2, 6, 7, 8}));

        // asked for by the caller: shown until the options are applied again
        panel.selectMethod(5);
        QCOMPARE(combo->currentData().toInt(), 5);
        panel.applyDisplayOptions();
        QCOMPARE(methods(combo), (QList<int>{1, 2, 6, 7, 8}));

        // all that is left belongs to a switched-off network: never empty
        theUiState.setHiddenSearchMethods({0, 12, 1, 2, 3, 5, 6, 8});
        panel.applyDisplayOptions();
        QCOMPARE(methods(combo), (QList<int>{7, 11}));
        panel.setTorrentSearchVisible(false);
        QCOMPARE(methods(combo), (QList<int>{0, 12, 3, 1, 2, 6, 8, 5}));

        theUiState.setHiddenSearchMethods({});
        panel.setTorrentSearchVisible(true);
        QCOMPARE(methods(combo), all);
    }

    /// The audio language filter: ed3k, indexers, and All Networks while ed3k joins it
    void audioLanguageFilter()
    {
        const bool ed3k = thePrefs.ed3kEnabled();
        const bool hide = thePrefs.ed3kHide();
        const auto restore = qScopeGuard([&] {
            thePrefs.setEd3kEnabled(ed3k);
            thePrefs.setEd3kHide(hide);
        });
        thePrefs.setEd3kHide(false);
        thePrefs.setEd3kEnabled(true);
        SearchPanel panel;
        auto* languages = panel.findChild<CheckComboBox*>(QStringLiteral("audioLanguageFilter"));
        QVERIFY(languages);
        const auto shownFor = [&](SearchType type) {
            panel.selectMethod(int(type));
            return !languages->isHidden();
        };
        for (const SearchType t : {SearchType::Ed3k, SearchType::Ed3kLive, SearchType::UsenetIndexer,
                                   SearchType::TorrentIndexer, SearchType::AllNetworks})
            QVERIFY2(shownFor(t), qPrintable(QString::number(int(t))));
        for (const SearchType t : {SearchType::Automatic, SearchType::Ed2kServer, SearchType::Ed2kGlobal,
                                   SearchType::Kademlia, SearchType::MetaUsenet})
            QVERIFY2(!shownFor(t), qPrintable(QString::number(int(t))));
        // hiding: ed3k is not asked beside the others, and no indexer is known
        thePrefs.setEd3kHide(true);
        QVERIFY(!shownFor(SearchType::AllNetworks));
        QVERIFY(shownFor(SearchType::Ed3k));

        QVERIFY(languages->values().join(u',').size() <= 128);   // fits the ed3k query
        languages->setCheckedValues({QStringLiteral("de"), QStringLiteral("pt-BR")});
        emit CountryFlagsNotifier::instance()->changed();   // filled again, checks kept
        QCOMPARE(languages->checkedValues(), (QStringList{QStringLiteral("de"), QStringLiteral("pt-BR")}));
    }

    /// Quality is read from names: any method. Subtitles: ed3k and indexers. "All" from two languages on.
    void mediaFilters()
    {
        const bool ed3k = thePrefs.ed3kEnabled();
        const auto restore = qScopeGuard([&] { thePrefs.setEd3kEnabled(ed3k); });
        thePrefs.setEd3kEnabled(true);
        SearchPanel panel;
        auto* quality = panel.findChild<CheckComboBox*>(QStringLiteral("videoQualityFilter"));
        auto* subtitles = panel.findChild<CheckComboBox*>(QStringLiteral("subtitleLanguageFilter"));
        auto* languages = panel.findChild<CheckComboBox*>(QStringLiteral("audioLanguageFilter"));
        auto* all = panel.findChild<QCheckBox*>(QStringLiteral("allAudioLanguages"));
        auto* codec = panel.findChild<QComboBox*>(QStringLiteral("codecFilter"));
        QVERIFY(quality && subtitles && languages && all && codec);
        QCOMPARE(codec->currentText(), QString());
        QVERIFY(codec->findText(QStringLiteral("hevc")) >= 0);
        panel.selectMethod(int(SearchType::Kademlia));
        QVERIFY(!quality->isHidden());
        QVERIFY(subtitles->isHidden());
        QVERIFY(all->isHidden());
        panel.selectMethod(int(SearchType::Ed3k));
        QVERIFY(!subtitles->isHidden());
        panel.selectMethod(int(SearchType::Ed3kLive));
        QVERIFY(subtitles->isHidden());
        panel.selectMethod(int(SearchType::UsenetIndexer));
        QVERIFY(!quality->isHidden());
        QVERIFY(!subtitles->isHidden());
        languages->setCheckedValues({QStringLiteral("fr")});
        QVERIFY(all->isHidden());
        languages->setCheckedValues({QStringLiteral("fr"), QStringLiteral("en")});
        QVERIFY(!all->isHidden());
    }

    /// An Automatic tab: its own icon with Merge networks on, else the network used
    void automaticTabIcon()
    {
        QTemporaryDir dir;
        const QString configDir = thePrefs.configDir();
        const bool merge = theUiState.searchMergeNetworks();
        const auto restore = qScopeGuard([&] {
            thePrefs.setConfigDir(configDir);
            theUiState.setSearchMergeNetworks(merge);
        });
        thePrefs.setConfigDir(dir.path());
        thePrefs.setStoreSearches(true);
        thePrefs.setUseOriginalIcons(true);
        QFile f(dir.filePath(QStringLiteral("StoredSearches.json")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        // Automatic that ran on Kad, a Kad search, and one stored before the method was kept
        f.write(R"({"version":1,"searches":[
            {"title":"a","method":3,"request":{"expression":"a","method":0},"results":[]},
            {"title":"b","method":3,"request":{"expression":"b","method":3},"results":[]},
            {"title":"c","method":3,"request":{"expression":"c"},"results":[]}]})");
        f.close();

        theUiState.setSearchMergeNetworks(true);
        SearchPanel panel;
        IpcClient ipc;
        panel.setIpcClient(&ipc);
        auto* tabs = panel.findChild<QTabBar*>();
        QVERIFY(tabs);
        QTRY_COMPARE(tabs->count(), 3);
        const auto shown = [tabs](int i) { return tabs->tabIcon(i).pixmap(16, 16).toImage(); };
        const auto file = [](const char* name) { return skinIcon(QStringLiteral(":/icons/") + QLatin1String(name)).pixmap(16, 16).toImage(); };
        QVERIFY(file("KadServer.ico") != file("SearchKad.ico"));
        QCOMPARE(shown(0), file("KadServer.ico"));
        QCOMPARE(shown(1), file("SearchKad.ico"));
        QCOMPARE(shown(2), file("SearchKad.ico"));

        QCheckBox* box = nullptr;
        for (auto* c : panel.findChildren<QCheckBox*>())
            if (c->text() == QLatin1String("Merge networks"))
                box = c;
        QVERIFY(box);
        box->setChecked(false);
        QCOMPARE(shown(0), file("SearchKad.ico"));
        box->setChecked(true);
        QCOMPARE(shown(0), file("KadServer.ico"));
    }

    /// Right-click on the empty result list before any search must not crash
    void resultMenuWithoutSearch()
    {
        for (const bool ext : {false, true}) {
            thePrefs.setShowExtControls(ext);
            SearchPanel panel;
            panel.show();
            QVERIFY(QTest::qWaitForWindowActive(&panel));
            for (auto* view : panel.findChildren<QAbstractItemView*>()) {
                if (view->contextMenuPolicy() != Qt::CustomContextMenu)
                    continue;
                QTimer::singleShot(50, [] {
                    if (auto* menu = QApplication::activePopupWidget())
                        menu->close();
                });
                emit view->customContextMenuRequested(QPoint(5, 5));
                QTest::qWait(100);
            }
        }
    }

    /// Older StoredSearches.json entries with mojibake or corrupted high-count siblings
    /// are repaired, collapsed, and promoted to clean Unicode names on load.
    void loadSearches_repairsMojibakeAndPrefersCleanChild()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());

        const QString prevConfigDir = AppConfig::configDirOverride();
        const bool prevStore = thePrefs.storeSearches();
        AppConfig::setConfigDirOverride(tmp.path());
        thePrefs.setStoreSearches(true);
        const auto restore = qScopeGuard([prevConfigDir, prevStore] {
            BackgroundFileWriter::instance().flush();
            AppConfig::setConfigDirOverride(prevConfigDir);
            thePrefs.setStoreSearches(prevStore);
        });

        const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");
        const QString mojibakeJp = QString::fromLatin1(cleanJp.toUtf8());
        const QString corruptZh = QStringLiteral("sample_\uFFFD\uFFFD.zip");
        const QString cleanZh = QStringLiteral("sample_\u4E2D\u6587\u6E2C\u8A66\u6A94\u6848.zip");
        const QString cleanKr = QStringLiteral("\uD55C\uAD6D\uC5B4\uD14C\uC2A4\uD2B8.mp3");
        const QString mojibakeKr = QString::fromLatin1(cleanKr.toUtf8());

        const QJsonObject row1{
            {QStringLiteral("hash"), QStringLiteral("11111111111111111111111111111111")},
            {QStringLiteral("fileName"), mojibakeJp},
            {QStringLiteral("fileSize"), 1024},
            {QStringLiteral("sourceCount"), 1},
            {QStringLiteral("children"), QJsonArray{
                QJsonObject{{QStringLiteral("fileName"), mojibakeJp}, {QStringLiteral("sourceCount"), 1}},
                QJsonObject{{QStringLiteral("fileName"), cleanJp}, {QStringLiteral("sourceCount"), 0}},
            }},
        };
        const QJsonObject row2{
            {QStringLiteral("hash"), QStringLiteral("22222222222222222222222222222222")},
            {QStringLiteral("fileName"), corruptZh},
            {QStringLiteral("fileSize"), 2048},
            {QStringLiteral("sourceCount"), 51},
            {QStringLiteral("children"), QJsonArray{
                QJsonObject{{QStringLiteral("fileName"), corruptZh}, {QStringLiteral("sourceCount"), 50}},
                QJsonObject{{QStringLiteral("fileName"), cleanZh}, {QStringLiteral("sourceCount"), 1}},
            }},
        };
        const QJsonObject row3{
            {QStringLiteral("hash"), QStringLiteral("33333333333333333333333333333333")},
            {QStringLiteral("fileName"), mojibakeKr},
            {QStringLiteral("fileSize"), 3072},
            {QStringLiteral("sourceCount"), 2},
        };
        const QJsonObject row4Kad{
            {QStringLiteral("hash"), QStringLiteral("44444444444444444444444444444444")},
            {QStringLiteral("fileName"), mojibakeJp},
            {QStringLiteral("fileSize"), 4096},
            {QStringLiteral("sourceCount"), 5},
            {QStringLiteral("isKad"), true},
            {QStringLiteral("children"), QJsonArray{
                QJsonObject{{QStringLiteral("fileName"), mojibakeJp}, {QStringLiteral("sourceCount"), 5}},
                QJsonObject{{QStringLiteral("fileName"), cleanJp}, {QStringLiteral("sourceCount"), 5}},
                QJsonObject{{QStringLiteral("fileName"), QStringLiteral("alt_name.zip")}, {QStringLiteral("sourceCount"), 2}},
            }},
        };

        const QJsonObject root{
            {QStringLiteral("version"), 1},
            {QStringLiteral("searches"), QJsonArray{
                QJsonObject{
                    {QStringLiteral("title"), QStringLiteral("unicode_test")},
                    {QStringLiteral("method"), 3},
                    {QStringLiteral("results"), QJsonArray{row1, row2, row3, row4Kad}},
                },
            }},
        };

        const QString storedPath = QDir(tmp.path()).filePath(QStringLiteral("StoredSearches.json"));
        QFile out(storedPath);
        QVERIFY(out.open(QIODevice::WriteOnly));
        out.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        out.close();

        IpcClient ipc;
        SearchPanel panel;
        panel.setIpcClient(&ipc);
        SearchResultsModel* model = nullptr;
        for (auto* view : panel.findChildren<QTreeView*>()) {
            if (auto* proxy = qobject_cast<QSortFilterProxyModel*>(view->model())) {
                if (auto* m = qobject_cast<SearchResultsModel*>(proxy->sourceModel())) {
                    model = m;
                    break;
                }
            }
            if (auto* m = qobject_cast<SearchResultsModel*>(view->model())) {
                model = m;
                break;
            }
        }
        QVERIFY(model != nullptr);
        QCOMPARE(model->rowCount(), 4);

        const QModelIndex idx0 = model->index(0, SearchResultsModel::ColFileName);
        QCOMPARE(idx0.data().toString(), cleanJp);
        QCOMPARE(model->rowCount(idx0), 0);

        const QModelIndex idx1 = model->index(1, SearchResultsModel::ColFileName);
        QCOMPARE(idx1.data().toString(), cleanZh);
        QCOMPARE(model->rowCount(idx1), 2);

        const QModelIndex idx2 = model->index(2, SearchResultsModel::ColFileName);
        QCOMPARE(idx2.data().toString(), cleanKr);

        const QModelIndex idx3 = model->index(3, SearchResultsModel::ColFileName);
        QCOMPARE(idx3.data().toString(), cleanJp);
        QCOMPARE(model->rowCount(idx3), 2);
        const SearchResultRow* kadRow = model->resultAt(3);
        QVERIFY(kadRow != nullptr);
        QCOMPARE(kadRow->children.size(), std::size_t{2});
        // Kad duplicate children merge by max, not sum
        QCOMPARE(kadRow->children[0].fileName, cleanJp);
        QCOMPARE(kadRow->children[0].sourceCount, int64_t{5});

        panel.saveSearches();
        BackgroundFileWriter::instance().flush();

        QFile in(storedPath);
        QVERIFY(in.open(QIODevice::ReadOnly));
        const QJsonDocument savedDoc = QJsonDocument::fromJson(in.readAll());
        QVERIFY(savedDoc.isObject());
        const QJsonArray savedResults = savedDoc.object()[QStringLiteral("searches")].toArray()
                                            .first().toObject()[QStringLiteral("results")].toArray();
        QCOMPARE(savedResults.size(), 4);
        QCOMPARE(savedResults[0].toObject()[QStringLiteral("fileName")].toString(), cleanJp);
        QVERIFY(savedResults[0].toObject()[QStringLiteral("children")].toArray().isEmpty());
        QCOMPARE(savedResults[1].toObject()[QStringLiteral("fileName")].toString(), cleanZh);
        QCOMPARE(savedResults[2].toObject()[QStringLiteral("fileName")].toString(), cleanKr);
        QCOMPARE(savedResults[3].toObject()[QStringLiteral("fileName")].toString(), cleanJp);
    }
};

QTEST_MAIN(tst_SearchHistory)
#include "tst_SearchHistory.moc"
