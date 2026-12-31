#pragma once

/// @file SmileyCodes.h
/// @brief The chat smiley codes and their matching rules (MFC's), for the desktop (icons)
///        and the qDonkey phone app (emoji). Qt Core only.

#include <QString>
#include <QStringView>

#include <span>

namespace eMule::SmileyCodes {

struct Code {
    const char* code;
    const char* icon;   ///< basename under qrc:/smileys/
};

/// One code per icon, in the picker's order (MFC SmileySelector.cpp).
[[nodiscard]] std::span<const Code> picker();

/// Every code known, in MFC's order.
[[nodiscard]] std::span<const Code> all();

/// Index in all() of the code at @p at of @p text, -1 none. A code counts only at the start
/// of the text or a line or after a space or '.', and only when a space, a line break or the
/// end follows (MFC CHTRichEditCtrl::AddSmileys). A phone keyboard's curly ' counts as '.
[[nodiscard]] int match(QStringView text, qsizetype at);

/// @p text with every code as the emoji nearest to its icon.
[[nodiscard]] QString toEmoji(const QString& text);

} // namespace eMule::SmileyCodes
