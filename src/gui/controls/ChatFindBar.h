#pragma once

/// @file ChatFindBar.h
/// @brief Find bar of the chat panes (Chat Rooms, Messages): Ctrl+F as in a document.
///
/// Marks every match on screen, the current one in another colour. Starts at the newest
/// match above the view's end and goes back in time from there: a chat is read from its end.

#include <QList>
#include <QPointer>
#include <QTextCursor>
#include <QTimer>
#include <QWidget>

class QLabel;
class QLineEdit;
class QTextBrowser;
class QToolButton;

namespace eMule {

class ChatFindBar : public QWidget {
    Q_OBJECT

public:
    /// @p scope: the shortcuts work while the focus is in it. Hidden until open().
    ChatFindBar(QWidget* scope, QWidget* parent);

    /// The pane to search; null (a tab without a log) closes the bar. An open bar keeps its
    /// text and searches the new pane.
    void setView(QTextBrowser* view);
    /// The pane now shows another chat: start at its newest match again.
    void restart();

    /// Shows the bar and takes the focus; text selected in the pane becomes the search text.
    void open();
    /// Hides the bar and its marks.
    void close();

    void findOlder() { step(-1); }
    void findNewer() { step(1); }

    [[nodiscard]] int matchCount() const { return static_cast<int>(m_matches.size()); }
    /// Index into the matches, oldest first; -1 = none
    [[nodiscard]] int currentMatch() const { return m_current; }

signals:
    /// Closed by the user: the focus belongs to the message line again.
    void closed();

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void step(int delta);
    /// Collects the matches anew; the current one stays, else the last at or before m_origin.
    void search();
    void setCurrent(int index);
    void forgetCurrent();
    /// Scrolls to the current match.
    void reveal();
    void onContentsChange();
    void updateMarks();
    void updateState();
    void watch();
    void unwatch();
    [[nodiscard]] int viewEnd() const;

    QPointer<QTextBrowser> m_view;
    QLineEdit* m_edit = nullptr;
    QLabel* m_count = nullptr;
    QToolButton* m_olderBtn = nullptr;
    QToolButton* m_newerBtn = nullptr;
    QTimer m_rescan;            ///< text came, went or was redrawn
    QTimer m_repaint;           ///< other lines on screen
    QList<int> m_matches;       ///< start positions, ascending
    int m_length = 0;           ///< of the text searched for
    int m_current = -1;
    int m_origin = 0;           ///< where the search starts
    int m_revision = -1;        ///< the document's, as last seen
    QTextCursor m_currentText;  ///< the current match; moves with lines trimmed above it
};

} // namespace eMule
