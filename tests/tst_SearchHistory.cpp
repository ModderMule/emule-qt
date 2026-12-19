#include "pch.h"
/// @file tst_SearchHistory.cpp
/// @brief Search name box history: Del / Ctrl+Del in the drop-down, context menu, Options reset.

#include "app/UiState.h"
#include "panels/SearchPanel.h"
#include "prefs/Preferences.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QCompleter>
#include <QLineEdit>
#include <QMenu>
#include <QScopeGuard>
#include <QStringListModel>
#include <QTest>
#include <QTimer>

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
        const QList<int> all{0, 3, 1, 2, 6, 7, 8, 5, 11};
        QCOMPARE(methods(combo), all);
        QCOMPARE(combo->currentData().toInt(), 3);

        // the current one and Kad go: the first left is picked
        theUiState.setHiddenSearchMethods({0, 3, 5, 11});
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
        theUiState.setHiddenSearchMethods({0, 1, 2, 3, 5, 6, 8});
        panel.applyDisplayOptions();
        QCOMPARE(methods(combo), (QList<int>{7, 11}));
        panel.setTorrentSearchVisible(false);
        QCOMPARE(methods(combo), (QList<int>{0, 3, 1, 2, 6, 8, 5}));

        theUiState.setHiddenSearchMethods({});
        panel.setTorrentSearchVisible(true);
        QCOMPARE(methods(combo), all);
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
};

QTEST_MAIN(tst_SearchHistory)
#include "tst_SearchHistory.moc"
