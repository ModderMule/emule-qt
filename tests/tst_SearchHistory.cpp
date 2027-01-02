#include "pch.h"
#include "MockCore.h"
/// @file tst_SearchHistory.cpp
/// @brief Search name box history: Del / Ctrl+Del in the drop-down, context menu, Options reset.

#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "app/UiState.h"
#include "controls/CheckComboBox.h"
#include "panels/SearchPanel.h"
#include "prefs/Preferences.h"
#include "search/SearchParams.h"
#include "utils/CountryFlags.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QFile>
#include <QLineEdit>
#include <QMenu>
#include <QScopeGuard>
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

    /// Open Folder: advanced mode only, for a file we have; grey while its folder is unknown (#376)
    void openFolderOfOwnFile()
    {
        QTemporaryDir dir;
        const QString configDir = thePrefs.configDir();
        const bool ext = thePrefs.showExtControls();
        const auto restore = qScopeGuard([&] {
            thePrefs.setConfigDir(configDir);
            thePrefs.setShowExtControls(ext);
        });
        thePrefs.setConfigDir(dir.path());
        thePrefs.setStoreSearches(true);
        QFile f(dir.filePath(QStringLiteral("StoredSearches.json")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(R"({"version":1,"searches":[{"title":"a","method":3,"request":{"expression":"a","method":3},"results":[
            {"hash":"11111111111111111111111111111111","fileName":"shared.bin","fileSize":1000,"sourceCount":1},
            {"hash":"22222222222222222222222222222222","fileName":"known.bin","fileSize":1000,"sourceCount":1},
            {"hash":"33333333333333333333333333333333","fileName":"loading.bin","fileSize":1000,"sourceCount":1},
            {"hash":"44444444444444444444444444444444","fileName":"new.bin","fileSize":1000,"sourceCount":1}]}]})");
        f.close();

        eMule::testing::MockCore core;
        core.onRequest = [&core, folder = dir.path()](const Ipc::IpcMessage& msg) {
            if (msg.type() != Ipc::IpcMsgType::GetKnownTypes) {
                core.reply(msg);
                return;
            }
            QCborArray types;
            QCborArray folders;
            for (const auto& v : msg.fieldArray(0)) {
                const QChar c = v.toString().at(0);
                types.append(c == u'1' ? 1 : c == u'2' ? 3 : c == u'3' ? 2 : 0);
                folders.append(c == u'1' || c == u'3' ? folder : QString());
            }
            Ipc::IpcMessage reply = Ipc::IpcMessage::makeResult(msg.seqId(), true, QCborValue(types));
            reply.append(QCborValue(folders));
            core.push(reply);
        };
        QVERIFY(core.listen());
        IpcClient ipc;
        ipc.connectToDaemon(QHostAddress::LocalHost, core.port());
        QTRY_VERIFY(ipc.isConnected());

        SearchPanel panel;
        panel.setIpcClient(&ipc);
        panel.show();
        QTreeView* list = nullptr;
        for (auto* v : panel.findChildren<QTreeView*>())
            if (v->model() && v->model()->rowCount() == 4)
                list = v;
        QVERIFY(list);
        const auto rowOf = [list](const QString& name) {
            const auto found = list->model()->match(list->model()->index(0, 0), Qt::DisplayRole, name, 1, Qt::MatchExactly);
            return found.value(0);
        };
        // -1: no entry, 0: grey, 1: enabled
        const auto entry = [&](const QString& name) {
            // not setCurrentIndex(): a Ctrl left over from keyClicks() would toggle
            list->selectionModel()->setCurrentIndex(rowOf(name), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
            emit list->customContextMenuRequested(QPoint(5, 5));
            int state = -1;
            for (auto* menu : panel.findChildren<QMenu*>())
                for (const QAction* a : menu->actions())
                    if (a->text() == QLatin1String("Open Folder"))
                        state = a->isEnabled() ? 1 : 0;
            if (auto* menu = QApplication::activePopupWidget())
                menu->close();
            return state;
        };
        thePrefs.setShowExtControls(true);
        QVERIFY(rowOf(QStringLiteral("shared.bin")).isValid());
        QTRY_COMPARE(entry(QStringLiteral("shared.bin")), 1);
        QCOMPARE(entry(QStringLiteral("known.bin")), 0);
        QCOMPARE(entry(QStringLiteral("loading.bin")), -1);   // not finished
        QCOMPARE(entry(QStringLiteral("new.bin")), -1);
        thePrefs.setShowExtControls(false);
        QCOMPARE(entry(QStringLiteral("shared.bin")), -1);
    }
};

QTEST_MAIN(tst_SearchHistory)
#include "tst_SearchHistory.moc"
