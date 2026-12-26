#pragma once

/// @file QrLinkDialog.h
/// @brief A link as QR code with a Copy button: Pair Phone and a room identity.

#include "dialogs/RememberedSizeDialog.h"

#include <QString>

class QLabel;
class QLineEdit;
class QVBoxLayout;

namespace eMule {

class QrLinkDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// The most characters of a link a phone's camera still reads off the screen
    static constexpr qsizetype kMaxLink = 1200;

    /// @p intro above the code, @p note (gray) below the link
    QrLinkDialog(const QString& title, const QString& intro, const QString& note, QWidget* parent = nullptr);

    /// Shows @p link; too long for a code: the link alone, saying so
    void setLink(const QString& link);
    [[nodiscard]] QString link() const { return m_link; }

protected:
    /// Another gray note under the first
    void addNote(const QString& text);
    /// @p widget between the link and the notes
    void addExtra(QWidget* widget);

private:
    QLabel* addText(const QString& text, bool note);

    QString m_link;
    QVBoxLayout* m_layout = nullptr;
    QLabel* m_code = nullptr;
    QLineEdit* m_edit = nullptr;
    QVBoxLayout* m_extras = nullptr;
    QVBoxLayout* m_notes = nullptr;
};

} // namespace eMule
