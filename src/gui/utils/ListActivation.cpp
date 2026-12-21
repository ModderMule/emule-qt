#include "pch.h"
/// @file ListActivation.cpp
/// @brief MFC list accelerators on Qt item views — see ListActivation.h.

#include "utils/ListActivation.h"

#include "dialogs/FindInListDialog.h"
#include "prefs/Preferences.h"

#include <QAbstractItemView>
#include <QAction>
#include <QMenu>
#include <QEvent>
#include <QKeyEvent>
#include <QItemSelectionModel>
#include <QKeySequence>
#include <QMouseEvent>
#include <QPersistentModelIndex>
#include <QTreeView>
#include <QWidget>

#include <algorithm>
#include <utility>

namespace eMule {

// ── helpers ────────────────────────────────────────────────────────────

namespace {

/// Everything that stops a keystroke from being a *plain* Enter. MFC's accelerator
/// entry names no modifier flag, which in an ACCELERATORS resource means it fires
/// only when none of Alt/Control/Shift is down. The keypad flag is not one of
/// those — the numeric-keypad Enter is still an Enter.
constexpr Qt::KeyboardModifiers kModifierMask =
    Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier;

/// Watches one list for its accelerators. Deliberately has no Q_OBJECT: it
/// declares no signal or slot, and eventFilter() is a plain virtual, so nothing
/// here needs a meta-object.
class ListKeyFilter : public QObject {
public:
    ListKeyFilter(QAbstractItemView* view, ListKeyHandlers handlers)
        : QObject(view)
        , m_view(view)
        , m_h(std::move(handlers))
    {
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() == QEvent::MouseButtonRelease && watched == m_view->viewport()
            && m_h.middleClick) {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() != Qt::MiddleButton)
                return QObject::eventFilter(watched, event);
            const QModelIndex index = m_view->indexAt(mouse->position().toPoint());
            if (!index.isValid())
                return true;
            if (auto* selection = m_view->selectionModel())
                selection->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect
                                                      | QItemSelectionModel::Rows);
            m_h.middleClick(m_view->currentIndex());
            return true;
        }
        if (event->type() != QEvent::KeyPress || watched != m_view)
            return QObject::eventFilter(watched, event);

        // An open cell editor owns the keyboard. Its Return commits the edit, and
        // QAbstractItemDelegate::eventFilter deliberately lets that key travel on —
        // QLineEdit then ignores it and Qt walks it up to the view, where it would
        // arrive here looking exactly like a keypress on the list itself. focusWidget()
        // is what tells the two apart: it names the editor while one is open and the
        // view once it has closed. Same for Del/⌫ and the clipboard keys.
        const QWidget* focus = m_view->focusWidget();
        if (focus && focus != m_view && m_view->isAncestorOf(focus))
            return QObject::eventFilter(watched, event);

        const auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter)
            return handleEnter(key);
        if (handleCommand(key))
            return true;
        return QObject::eventFilter(watched, event);
    }

private:
    bool handleEnter(const QKeyEvent* key)
    {
        const Qt::KeyboardModifiers modifiers = key->modifiers();
        const bool alt = modifiers.testFlag(Qt::AltModifier);
        if (!alt && (modifiers & kModifierMask) != Qt::NoModifier)
            return false;

        // Both accelerators are swallowed whether or not this list acts on them, which
        // is what the original does: PreTranslateMessage returns TRUE for either
        // (srchybrid/MuleListCtrl.cpp:1508,1516) and a control with no case for the
        // command simply does nothing. Letting one through instead would hand Enter to
        // QAbstractItemView, which answers it by opening a cell editor.
        const QModelIndex             current = m_view->currentIndex();
        const ListActivationHandler& handler = alt ? m_h.details : m_h.activate;
        if (current.isValid() && handler)
            handler(current);
        return true;
    }

    /// The MPG_* / MP_* keys. True when the key was answered (and so swallowed);
    /// an unbound key travels on, so Qt's own handling (e.g. ⌫ keyboard search) stays.
    bool handleCommand(const QKeyEvent* key)
    {
        const bool plain = (key->modifiers() & kModifierMask) == Qt::NoModifier;
        auto run = [](const ListCommandHandler& handler) {
            if (!handler)
                return false;
            handler();
            return true;
        };

        if (plain) {
            switch (key->key()) {
            case Qt::Key_Delete:
            case Qt::Key_Backspace: return run(m_h.remove);
            case Qt::Key_F2:        return run(m_h.rename);
            case Qt::Key_F5:        return run(m_h.refresh);
            case Qt::Key_Insert:    return run(m_h.insert);
            case Qt::Key_Space:     return m_h.toggle && m_h.toggle();
            case Qt::Key_Escape:
                if (!m_h.escapeDeselects || !m_view->selectionModel() || !m_view->selectionModel()->hasSelection())
                    return false;
                m_view->clearSelection();
                return true;
            default:                break;
            }
        }
        if (key->key() == Qt::Key_F2 && (key->modifiers() & kModifierMask) == Qt::ControlModifier)
            return run(m_h.renameAll);

        const QKeyCombination combo(key->modifiers() & kModifierMask, Qt::Key(key->key()));
        if (combo == listKeySequence(ListKey::Pause)[0])
            return run(m_h.pause);
        if (combo == listKeySequence(ListKey::Stop)[0])
            return run(m_h.stop);
        if (combo == listKeySequence(ListKey::Resume)[0])
            return run(m_h.resume);

        if (key->matches(QKeySequence::Copy))
            return run(m_h.copy);
        if (key->matches(QKeySequence::Paste))
            return run(m_h.paste);
        if (key->matches(QKeySequence::Cut))
            return run(m_h.cut);

        if (m_h.find) {
            const bool start = key->matches(QKeySequence::Find);
            const bool next = key->matches(QKeySequence::FindNext);
            const bool prev = key->matches(QKeySequence::FindPrevious);
            if (start || next || prev) {
                const QPersistentModelIndex before = m_view->currentIndex();
                if (start)
                    showFindInListDialog(m_view->window(), m_view);
                else
                    findNextInList(m_view->window(), m_view, prev);
                const QModelIndex after = m_view->currentIndex();
                if (m_h.found && after.isValid() && after != before)
                    m_h.found(after);
                return true;
            }
        }

        if (m_h.expandKeys && key->modifiers().testFlag(Qt::AltModifier)
            && (key->key() == Qt::Key_Right || key->key() == Qt::Key_Left)) {
            auto* tree = qobject_cast<QTreeView*>(m_view);
            QModelIndex current = m_view->currentIndex();
            if (!tree || !current.isValid())
                return false;
            current = current.siblingAtColumn(0);
            if (key->key() == Qt::Key_Right)
                tree->expand(current);
            else
                tree->collapse(current.parent().isValid() ? current.parent() : current);
            return true;
        }
        return false;
    }

    QAbstractItemView* m_view;
    ListKeyHandlers    m_h;
};

} // anonymous namespace

// ── public API ─────────────────────────────────────────────────────────

QKeySequence listKeySequence(ListKey key)
{
#ifdef Q_OS_MACOS
    constexpr Qt::Key kEnter = Qt::Key_Return;
    constexpr Qt::Key kDelete = Qt::Key_Backspace;   // the Mac's delete key
#else
    constexpr Qt::Key kEnter = Qt::Key_Enter;
    constexpr Qt::Key kDelete = Qt::Key_Delete;
#endif
    switch (key) {
    case ListKey::Activate:  return QKeySequence(kEnter);
    case ListKey::Details:   return QKeySequence(Qt::ALT | kEnter);
    case ListKey::Remove:    return QKeySequence(kDelete);
    case ListKey::Rename:    return QKeySequence(Qt::Key_F2);
    case ListKey::RenameAll: return QKeySequence(Qt::CTRL | Qt::Key_F2);
    case ListKey::Copy:      return QKeySequence(QKeySequence::Copy);
    case ListKey::Paste:     return QKeySequence(QKeySequence::Paste);
    case ListKey::Cut:       return QKeySequence(QKeySequence::Cut);
    case ListKey::Insert:    return QKeySequence(Qt::Key_Insert);
    case ListKey::Refresh:   return QKeySequence(Qt::Key_F5);
    case ListKey::Find:      return QKeySequence(QKeySequence::Find);
    case ListKey::Pause:     return QKeySequence(Qt::CTRL | Qt::Key_P);
    case ListKey::Stop:      return QKeySequence(Qt::CTRL | Qt::Key_S);
    case ListKey::Resume:    return QKeySequence(Qt::CTRL | Qt::Key_R);
    }
    return {};
}

QAction* showListKey(QAction* action, ListKey key)
{
    if (!action)
        return action;
    // only a text hint: a real QAction shortcut in a menu would steal Return from it
    action->setProperty("listKeyHint", listKeySequence(key).toString(QKeySequence::NativeText));
    for (QObject* owner : action->associatedObjects()) {
        auto* menu = qobject_cast<QMenu*>(owner);
        if (!menu || menu->property("listKeyHook").toBool())
            continue;
        menu->setProperty("listKeyHook", true);
        QObject::connect(menu, &QMenu::aboutToShow, menu, [menu] {
            const bool show = thePrefs.showExtControls();
            for (QAction* a : menu->actions()) {
                const QString hint = a->property("listKeyHint").toString();
                if (hint.isEmpty())
                    continue;
                const QString plain = a->text().section(QLatin1Char('\t'), 0, 0);
                const QString text = show ? plain + QLatin1Char('\t') + hint : plain;
                if (text == a->text())
                    continue;
                // a toolbar sharing the action derives label + tooltip from text(): pin them first
                const bool shared = std::ranges::any_of(a->associatedObjects(),
                                                        [](QObject* o) { return !qobject_cast<QMenu*>(o); });
                if (shared) {
                    a->setIconText(a->iconText().section(QLatin1Char('\t'), 0, 0));
                    a->setToolTip(a->toolTip().section(QLatin1Char('\t'), 0, 0));
                }
                a->setText(text);
            }
        });
    }
    return action;
}

void bindListActivation(QAbstractItemView* view,
                        ListActivationHandler activate,
                        ListActivationHandler details)
{
    if (!view)
        return;

    // On the view itself, not its viewport: a list control has the keyboard focus
    // and handles key events in person, and an open cell editor is a separate
    // focus widget whose Return never reaches here — which is what keeps the
    // editable lists editable.
    ListKeyHandlers handlers;
    handlers.activate = std::move(activate);
    handlers.details = std::move(details);
    bindListKeys(view, std::move(handlers));
}

void bindListKeys(QAbstractItemView* view, ListKeyHandlers handlers)
{
    if (!view)
        return;
    const bool watchMouse = static_cast<bool>(handlers.middleClick);
    auto* filter = new ListKeyFilter(view, std::move(handlers));
    view->installEventFilter(filter);
    if (watchMouse)
        view->viewport()->installEventFilter(filter);
}

} // namespace eMule
