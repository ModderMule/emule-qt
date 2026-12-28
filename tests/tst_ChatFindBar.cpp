/// @file tst_ChatFindBar.cpp
/// @brief Find bar of the chat panes: matches, stepping, text that comes and goes meanwhile.

#include "controls/ChatFindBar.h"
#include "controls/LogTextView.h"

#include <QLineEdit>
#include <QSignalSpy>
#include <QTextBlock>
#include <QTextDocument>
#include <QVBoxLayout>
#include <QtTest>

#include <memory>

using eMule::ChatFindBar;
using eMule::LogTextView;

class tst_ChatFindBar : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        m_win = std::make_unique<QWidget>();
        auto* layout = new QVBoxLayout(m_win.get());
        m_view = new LogTextView(m_win.get());
        m_view->setReadOnly(true);
        layout->addWidget(m_view);
        m_bar = new ChatFindBar(m_win.get(), m_win.get());
        m_bar->setView(m_view);
        layout->addWidget(m_bar);
        m_line = new QLineEdit(m_win.get());
        layout->addWidget(m_line);
        m_edit = m_bar->findChild<QLineEdit*>();
        m_win->resize(500, 300);
        m_win->show();
        m_win->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(m_win.get()));
        for (int i = 0; i < 200; ++i)
            m_view->append(i % 50 == 0 ? QStringLiteral("<b>bob:</b> The <i>Need</i>le %1").arg(i) : QStringLiteral("line %1").arg(i));
        m_line->setFocus();
        QCoreApplication::processEvents();
    }
    void cleanup() { m_win.reset(); }

    // Ctrl+F from the message line; Enter goes back in time and wraps; Esc ends it
    void keys()
    {
        QSignalSpy closed(m_bar, &ChatFindBar::closed);
        QTest::keySequence(m_win.get(), QKeySequence::Find);
        QVERIFY(m_bar->isVisible());
        QTRY_VERIFY(m_edit->hasFocus());
        QTest::keyClicks(m_edit, QStringLiteral("needle"));   // any case, across formats
        QCOMPARE(m_bar->matchCount(), 4);
        QCOMPARE(m_bar->currentMatch(), 3);   // the newest
        QVERIFY(currentOnScreen());
        QTest::keyClick(m_edit, Qt::Key_Return);
        QCOMPARE(m_bar->currentMatch(), 2);
        QVERIFY(currentOnScreen());
        QVERIFY(!m_view->isFollowing());
        QTest::keyClick(m_edit, Qt::Key_Return, Qt::ShiftModifier);
        QTest::keyClick(m_edit, Qt::Key_Return, Qt::ShiftModifier);
        QCOMPARE(m_bar->currentMatch(), 0);
        QVERIFY(currentOnScreen());
        QTest::keyClick(m_edit, Qt::Key_Escape);
        QVERIFY(m_bar->isHidden());
        QCOMPARE(closed.count(), 1);
        QVERIFY(m_view->extraSelections().isEmpty());
    }

    void noMatch()
    {
        m_bar->open();
        m_edit->setText(QStringLiteral("nothing like it"));
        QCOMPARE(m_bar->matchCount(), 0);
        QCOMPARE(m_bar->currentMatch(), -1);
        QTest::keyClick(m_edit, Qt::Key_Return);
        QCOMPARE(m_bar->currentMatch(), -1);
    }

    // a wrong first letter does not move where the search starts
    void typingKeepsTheStart()
    {
        m_bar->open();
        m_edit->setText(QStringLiteral("line 1"));
        m_bar->findOlder();
        m_bar->close();
        m_view->scrollToBottom();
        m_edit->clear();
        m_bar->open();
        m_edit->setText(QStringLiteral("needle 0"));
        QCOMPARE(m_bar->matchCount(), 1);
        m_edit->setText(QStringLiteral("needle"));
        QCOMPARE(m_bar->currentMatch(), 3);
    }

    // new messages, a trim of the oldest lines and a redraw keep the current match
    void textChanges()
    {
        m_bar->open();
        m_edit->setText(QStringLiteral("needle"));
        m_bar->findOlder();
        QCOMPARE(m_bar->currentMatch(), 2);
        m_view->append(QStringLiteral("a new needle"));
        QTRY_COMPARE(m_bar->matchCount(), 5);
        QCOMPARE(m_bar->currentMatch(), 2);

        QTextCursor c(m_view->document());
        c.movePosition(QTextCursor::NextBlock, QTextCursor::KeepAnchor, 10);
        c.removeSelectedText();
        QTRY_COMPARE(m_bar->matchCount(), 4);
        QCOMPARE(m_bar->currentMatch(), 1);

        const QString html = m_view->toHtml();
        m_view->clear();
        m_view->setHtml(html);
        QTest::qWait(150);
        QCOMPARE(m_bar->matchCount(), 4);
        QCOMPARE(m_bar->currentMatch(), 1);

        m_view->clear();   // and an emptied pane is no trouble
        QTRY_COMPARE(m_bar->matchCount(), 0);
        m_bar->findOlder();
    }

    // another tab: same text, its own matches; a tab without a log closes the bar
    void otherView()
    {
        auto other = std::make_unique<LogTextView>();
        other->append(QStringLiteral("one needle here"));
        m_bar->open();
        m_edit->setText(QStringLiteral("needle"));
        m_bar->setView(other.get());
        QVERIFY(m_view->extraSelections().isEmpty());
        QCOMPARE(m_bar->matchCount(), 1);
        other.reset();   // a closed tab
        m_bar->findOlder();
        m_bar->setView(m_view);
        QCOMPARE(m_bar->matchCount(), 4);
        m_bar->setView(nullptr);
        QVERIFY(m_bar->isHidden());
        m_bar->open();
        QVERIFY(m_bar->isHidden());
    }

    void restartsAtTheNewest()
    {
        m_bar->open();
        m_edit->setText(QStringLiteral("needle"));
        m_bar->findOlder();
        m_bar->restart();
        QCOMPARE(m_bar->currentMatch(), 3);
    }

private:
    [[nodiscard]] bool currentOnScreen() const
    {
        return m_view->viewport()->rect().contains(m_view->cursorRect())
            && m_view->textCursor().block().text().contains(QStringLiteral("needle"), Qt::CaseInsensitive);
    }

    std::unique_ptr<QWidget> m_win;
    LogTextView* m_view = nullptr;
    ChatFindBar* m_bar = nullptr;
    QLineEdit* m_edit = nullptr;
    QLineEdit* m_line = nullptr;
};

QTEST_MAIN(tst_ChatFindBar)
#include "tst_ChatFindBar.moc"
