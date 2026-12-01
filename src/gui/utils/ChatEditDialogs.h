#pragma once

/// @file ChatEditDialogs.h
/// @brief Editing and deleting an own ed3k message (room.md §2.8, chat.md §2): shared texts
/// and the edit box of the IRC and Messages panels.

#include <QCoreApplication>
#include <QInputDialog>
#include <QString>
#include <QWidget>

#include <functional>

namespace eMule {

class ChatEditDialogs {
    Q_DECLARE_TR_FUNCTIONS(eMule::ChatEditDialogs)

public:
    static constexpr qsizetype kMaxBytes = 4096;   ///< one message (chat.md §1)

    /// What a deletion does: others may keep the message.
    [[nodiscard]] static QString deleteText()
    {
        return tr("Delete this message for everyone?\n\nOther clients hide it, but anyone who already received it can keep it. "
                  "Older clients keep showing it.");
    }

    /// Asks for a new text; @p done when it changed and fits.
    static void editText(QWidget* parent, const QString& text, const std::function<void(const QString&)>& done)
    {
        auto* dlg = new QInputDialog(parent);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->setOption(QInputDialog::UsePlainTextEditForTextInput);
        dlg->setWindowTitle(tr("Edit message"));
        dlg->setLabelText(tr("New text:"));
        dlg->setTextValue(text);
        QObject::connect(dlg, &QInputDialog::textValueSelected, parent, [text, done](const QString& edited) {
            const QString t = edited.trimmed();
            if (!t.isEmpty() && t != text)
                done(fit(t));
        });
        dlg->open();
    }

private:
    /// Cut at a character to what one message holds.
    static QString fit(QString t)
    {
        while (t.toUtf8().size() > kMaxBytes)
            t.chop(t.size() > 1 && t.back().isLowSurrogate() ? 2 : 1);
        return t;
    }
};

} // namespace eMule
