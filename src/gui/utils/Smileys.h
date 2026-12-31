#pragma once

/// @file Smileys.h
/// @brief Chat smileys for the Messages and IRC panes — MFC's table and matching rules.
///
/// Matching runs on the raw text, before any HTML escaping: a code such as ">_>" never
/// survives toHtmlEscaped() as itself. protect() swaps each code for a private-use
/// placeholder, the caller escapes (or renders mIRC codes) as usual — placeholders pass
/// through untouched — and expand() turns them into images.

#include "utils/SmileyCodes.h"

#include <QString>

#include <span>

namespace eMule::Smileys {

using Smiley = SmileyCodes::Code;

/// One code per icon, in the picker's order (MFC SmileySelector.cpp).
[[nodiscard]] std::span<const Smiley> picker();

/// @p raw with every smiley code replaced by a placeholder. The codes and
/// where they count: SmileyCodes.h, shared with the phone app. Placeholder characters already
/// in @p raw are dropped, so a peer cannot inject an image.
[[nodiscard]] QString protect(const QString& raw);

/// Whether @p raw begins / ends with a code that is drawn as an image.
[[nodiscard]] bool startsWithCode(const QString& raw);
[[nodiscard]] bool endsWithCode(const QString& raw);

/// @p html with each placeholder replaced by its 16x16 image.
[[nodiscard]] QString expand(const QString& html);

/// Plain text to HTML: escaped, with smileys as images.
[[nodiscard]] QString render(const QString& raw);

} // namespace eMule::Smileys
