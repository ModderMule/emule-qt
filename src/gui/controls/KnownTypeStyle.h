#pragma once

/// @file KnownTypeStyle.h
/// @brief How an "we already have this" verdict looks in a results list.
///
/// Shared by SearchResultsModel and IndexerResultsModel so the two search tabs
/// cannot drift apart. Both read the same numbering — SearchFile::KnownType on
/// the ED2K side, and GetUsenetKnownTypes reuses it deliberately so this one
/// helper serves both.

#include "app/SkinColors.h"
#include "utils/Appearance.h"

#include <QColor>
#include <QObject>
#include <QString>

namespace eMule {

/// Display string, matching MFC's Known column. Empty for "we know nothing",
/// which is the common case and reads better as a blank cell than as a word.
[[nodiscard]] inline QString knownTypeString(int knownType)
{
    switch (knownType) {
    case 1:  return QObject::tr("Shared");
    case 2:  return QObject::tr("Downloading");
    case 3:  return QObject::tr("Known");
    case 4:  return QObject::tr("Cancelled");
    default: return {};
    }
}

/// Row colour, one per state: Shared green, Downloading red, Known blue, Cancelled
/// amber (MFC used red/green pairs). Skin keys still win. An invalid QColor
/// means "leave the row alone". @p paused: a Downloading file that is paused or stopped.
[[nodiscard]] inline QColor knownTypeColor(int knownType, bool paused = false)
{
    // MFC SearchListCtrl.cpp:1488-1492 skin keys; Cancelled has none
    const auto skinned = [](const char* key) {
        return SkinColors::instance().color(QStringLiteral("SearchResultsLv") + QLatin1StringView(key));
    };
    std::optional<QColor> skin;
    // MFC reads Fg_DownloadStopped without the list prefix; the prefixed one is ours
    if (knownType == 2 && paused)
        skin = SkinColors::instance().color(QStringList{QStringLiteral("Fg_DownloadStopped"),
                                                        QStringLiteral("SearchResultsLvFg_DownloadStopped")});
    switch (skin ? 0 : knownType) {
    case 1: skin = skinned("Fg_Sharing"); break;
    case 2: skin = skinned("Fg_Downloading"); break;
    case 3: skin = skinned("Fg_Known"); break;
    default: break;
    }
    if (skin)
        return *skin;

    switch (knownType) {
    case 1:  return roleColor(TextRole::Good);      // Shared
    case 2:  return roleColor(TextRole::Error);     // Downloading
    case 3:  return roleColor(TextRole::Success);   // Known
    case 4:  return roleColor(TextRole::Caution);   // Cancelled
    default: return {};
    }
}

} // namespace eMule
