#include "pch.h"
/// @file ChatFindBar.cpp
/// @brief Find bar of the chat panes — implementation.

#include "controls/ChatFindBar.h"

#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QScrollBar>
#include <QShortcut>
#include <QStyle>
#include <QTextBrowser>
#include <QTextDocument>
#include <QToolButton>

#include <algorithm>
#include <limits>

namespace eMule {

namespace {

constexpr int kRescanMs = 100;
// black on these reads in light and dark schemes
constexpr QRgb kMatchColor = 0xFFFFE97F;
constexpr QRgb kCurrentColor = 0xFFFF9632;

} // namespace

ChatFindBar::ChatFindBar(QWidget* scope, QWidget* parent)
    : QWidget(parent)
{
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(4, 2, 4, 2);
    row->setSpacing(4);

    m_edit = new QLineEdit(this);
    m_edit->setPlaceholderText(tr("Find in chat"));
    m_edit->setClearButtonEnabled(true);
    m_edit->installEventFilter(this);
    row->addWidget(m_edit, 1);

    m_count = new QLabel(this);
    row->addWidget(m_count);

    const auto button = [this, row](const QString& tip) {
        auto* b = new QToolButton(this);
        b->setAutoRaise(true);
        b->setToolTip(tip);
        b->setAccessibleName(tip);
        row->addWidget(b);
        return b;
    };
    m_olderBtn = button(tr("Older match (Enter)"));
    m_olderBtn->setArrowType(Qt::UpArrow);
    m_newerBtn = button(tr("Newer match (Shift+Enter)"));
    m_newerBtn->setArrowType(Qt::DownArrow);
    auto* closeBtn = button(tr("Close"));
    closeBtn->setIcon(style()->standardIcon(QStyle::SP_TitleBarCloseButton));

    const auto userClose = [this] {
        close();
        emit closed();
    };
    connect(m_olderBtn, &QToolButton::clicked, this, &ChatFindBar::findOlder);
    connect(m_newerBtn, &QToolButton::clicked, this, &ChatFindBar::findNewer);
    connect(closeBtn, &QToolButton::clicked, this, userClose);
    connect(m_edit, &QLineEdit::textChanged, this, [this] {
        forgetCurrent();   // from the same place, not from the last text's match
        search();
        reveal();
    });

    const auto shortcut = [this](const QKeySequence& keys, QWidget* owner, auto slot) {
        auto* s = new QShortcut(keys, owner);
        s->setContext(Qt::WidgetWithChildrenShortcut);
        connect(s, &QShortcut::activated, this, slot);
    };
    shortcut(QKeySequence::Find, scope, [this] { open(); });
    shortcut(QKeySequence::FindNext, scope, [this] { isHidden() ? open() : findOlder(); });
    shortcut(QKeySequence::FindPrevious, scope, [this] { isHidden() ? open() : findNewer(); });
    shortcut(QKeySequence(Qt::Key_Escape), this, userClose);

    m_rescan.setSingleShot(true);
    m_rescan.setInterval(kRescanMs);
    connect(&m_rescan, &QTimer::timeout, this, &ChatFindBar::search);
    m_repaint.setSingleShot(true);
    m_repaint.setInterval(0);
    connect(&m_repaint, &QTimer::timeout, this, &ChatFindBar::updateMarks);

    updateState();
    hide();
}

void ChatFindBar::setView(QTextBrowser* view)
{
    if (view == m_view)
        return;
    const bool shown = !isHidden();
    if (shown)
        unwatch();
    m_view = view;
    if (!shown)
        return;
    if (!view) {
        hide();
        return;
    }
    watch();
    search();
}

void ChatFindBar::restart()
{
    if (isHidden())
        return;
    forgetCurrent();
    m_origin = std::numeric_limits<int>::max();
    search();
}

void ChatFindBar::open()
{
    if (!m_view)
        return;
    if (isHidden()) {
        watch();
        show();
        if (parentWidget() && parentWidget()->layout())
            parentWidget()->layout()->activate();   // the pane has its new height before a match is scrolled to
    }
    // a selection within one line, as documents do
    const QString selected = m_view->textCursor().selectedText();
    if (!selected.isEmpty() && !selected.contains(QChar::ParagraphSeparator) && !selected.contains(QChar::LineSeparator)
        && !selected.contains(QChar::ObjectReplacementCharacter))
        m_edit->setText(selected);
    m_edit->setFocus(Qt::ShortcutFocusReason);
    m_edit->selectAll();
    if (m_matches.isEmpty()) {   // reopened with the last text
        search();
        reveal();
    }
}

void ChatFindBar::close()
{
    if (isHidden())
        return;
    unwatch();
    hide();
}

bool ChatFindBar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_edit && event->type() == QEvent::KeyPress) {
        const auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
            step(key->modifiers().testFlag(Qt::ShiftModifier) ? 1 : -1);
            return true;
        }
    } else if (event->type() == QEvent::Resize && m_view && watched == m_view->viewport()) {
        m_repaint.start();
    }
    return QWidget::eventFilter(watched, event);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void ChatFindBar::watch()
{
    forgetCurrent();
    m_origin = viewEnd();
    m_revision = m_view->document()->revision();
    connect(m_view->document(), &QTextDocument::contentsChange, this, &ChatFindBar::onContentsChange);
    const QScrollBar* bar = m_view->verticalScrollBar();
    connect(bar, &QScrollBar::valueChanged, &m_repaint, qOverload<>(&QTimer::start));
    connect(bar, &QScrollBar::rangeChanged, &m_repaint, qOverload<>(&QTimer::start));
    m_view->viewport()->installEventFilter(this);
}

void ChatFindBar::unwatch()
{
    m_rescan.stop();
    m_repaint.stop();
    m_matches.clear();
    forgetCurrent();
    if (!m_view)
        return;
    disconnect(m_view->document(), nullptr, this, nullptr);
    disconnect(m_view->verticalScrollBar(), nullptr, &m_repaint, nullptr);
    m_view->viewport()->removeEventFilter(this);
    m_view->setExtraSelections({});
}

void ChatFindBar::step(int delta)
{
    if (isHidden() || !m_view)
        return;
    if (m_rescan.isActive()) {
        m_rescan.stop();
        search();
    }
    if (m_matches.isEmpty())
        return;
    const int n = matchCount();
    setCurrent((m_current + delta + n) % n);
    m_origin = m_matches.at(m_current);
    reveal();
}

void ChatFindBar::search()
{
    // the current match where it is now; gone with a trim or a redraw: near where it was
    int origin = m_origin;
    if (m_currentText.hasSelection())
        origin = m_currentText.selectionStart();
    else if (m_current >= 0)
        origin = m_matches.at(m_current);
    m_matches.clear();
    m_current = -1;
    const QString text = m_edit->text();
    m_length = static_cast<int>(text.size());
    if (!m_view || text.isEmpty()) {
        updateMarks();
        updateState();
        return;
    }
    QTextDocument* doc = m_view->document();
    for (QTextCursor c = doc->find(text); !c.isNull(); c = doc->find(text, c))
        m_matches.append(c.selectionStart());
    if (!m_matches.isEmpty()) {
        const auto after = std::ranges::upper_bound(m_matches, origin);
        setCurrent(std::max(0, static_cast<int>(after - m_matches.begin()) - 1));
    }
    updateMarks();
    updateState();
}

void ChatFindBar::setCurrent(int index)
{
    m_current = index;
    m_currentText = QTextCursor(m_view->document());
    m_currentText.setPosition(m_matches.at(index));
    m_currentText.setPosition(m_matches.at(index) + m_length, QTextCursor::KeepAnchor);
}

void ChatFindBar::forgetCurrent()
{
    m_current = -1;
    m_currentText = {};
}

void ChatFindBar::reveal()
{
    if (!m_view || m_current < 0)
        return;
    QTextCursor c(m_view->document());
    c.setPosition(m_matches.at(m_current));
    const QRect page = m_view->viewport()->rect();
    const bool onScreen = page.contains(m_view->cursorRect(c));
    m_view->setTextCursor(c);
    if (!onScreen) {   // setTextCursor() leaves it at the edge
        QScrollBar* bar = m_view->verticalScrollBar();
        bar->setValue(bar->value() + m_view->cursorRect(c).center().y() - page.center().y());
    }
    updateMarks();
    updateState();
}

void ChatFindBar::onContentsChange()
{
    // a frame of a room's video marks the document dirty, its text is the same
    const int revision = m_view ? m_view->document()->revision() : -1;
    if (revision == m_revision)
        return;
    m_revision = revision;
    if (!m_rescan.isActive())
        m_rescan.start();
}

void ChatFindBar::updateMarks()
{
    if (!m_view)
        return;
    // only what is on screen: a letter has thousands of matches in a long log
    QList<QTextEdit::ExtraSelection> marks;
    if (!m_matches.isEmpty()) {
        const int first = m_view->cursorForPosition(QPoint(0, 0)).position() - m_length;
        const int last = viewEnd();
        const int end = m_view->document()->characterCount();
        for (auto it = std::ranges::lower_bound(m_matches, first); it != m_matches.end() && *it <= last; ++it) {
            if (*it + m_length >= end)
                break;   // trimmed since, a rescan is due
            QTextEdit::ExtraSelection mark;
            mark.cursor = QTextCursor(m_view->document());
            mark.cursor.setPosition(*it);
            mark.cursor.setPosition(*it + m_length, QTextCursor::KeepAnchor);
            const bool current = it - m_matches.begin() == m_current;
            mark.format.setBackground(QColor::fromRgb(current ? kCurrentColor : kMatchColor));
            mark.format.setForeground(Qt::black);
            marks.append(mark);
        }
    }
    m_view->setExtraSelections(marks);
}

void ChatFindBar::updateState()
{
    const bool any = !m_matches.isEmpty();
    m_olderBtn->setEnabled(any);
    m_newerBtn->setEnabled(any);
    if (m_edit->text().isEmpty())
        m_count->clear();
    else if (any)
        m_count->setText(tr("%1 of %2").arg(m_current + 1).arg(matchCount()));
    else
        m_count->setText(tr("No matches"));
}

int ChatFindBar::viewEnd() const
{
    const QRect page = m_view->viewport()->rect();
    return m_view->cursorForPosition(page.bottomRight()).position();
}

} // namespace eMule
