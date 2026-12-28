#pragma once

/// @file SmileyPicker.h
/// @brief Smiley button pop-up of the Messages and IRC/rooms panes: recently used,
///        the MFC smileys, then Unicode emoji in groups.
///
/// Emoji go out as plain Unicode text, so nothing changes on the wire.

#include <QMenu>
#include <QString>
#include <QStringList>

class QLineEdit;
class QToolButton;
class QWidget;

namespace eMule {

class SmileyPicker : public QMenu {
    Q_OBJECT

public:
    enum class Emoji { Offer, Hide };   ///< Hide: the target can't carry Unicode (IRC without UTF-8)

    /// Opens above @p anchor; the pick goes into @p input at the cursor.
    static void open(QToolButton* anchor, QLineEdit* input, Emoji emoji = Emoji::Offer);

    SmileyPicker(QLineEdit* input, Emoji emoji, QWidget* parent = nullptr);

    /// @p code into @p input, replacing a selection. A classic code gets the spaces it needs
    /// to be drawn as an image (Smileys::protect), an emoji only next to such a code.
    static void insertInto(QLineEdit* input, const QString& code);

private:
    void addSection(QWidget* host, const QString& title, const QStringList& codes);
    void pick(const QString& code);

    QLineEdit* m_input;
};

} // namespace eMule
