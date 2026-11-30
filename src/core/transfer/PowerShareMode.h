#pragma once

/// @file PowerShareMode.h
/// @brief PowerShare mode of a shared file and the automatic mode's rule.

#include "utils/Types.h"

#include <QString>
#include <QStringList>

#include <algorithm>
#include <optional>

namespace eMule {

enum class PowerShareMode : uint8 { Off = 0, On = 1, Auto = 2 };

/// Per-file value for "as in the options".
inline constexpr int kPowerShareDefault = -1;

/// The automatic mode's limits (thePrefs.powerShare*).
struct PowerShareRule {
    uint32 onSources = 2;    ///< on at this many complete sources or fewer (us included)
    uint32 offSources = 5;   ///< off at this many or more
    uint32 stopCopies = 3;   ///< off once we uploaded the file this often, 0 = never
    QStringList keywords = {};   ///< only files with one of them in the name; empty = all

    /// @param on        currently on
    /// @param complete  estimated complete sources, unset = unknown
    /// @param copies    all-time uploaded bytes / size
    [[nodiscard]] bool wanted(bool on, std::optional<uint32> complete, double copies) const
    {
        if (stopped(copies))
            return false;
        // Unknown is not "rare": only the copies limit the file then, and without that
        // limit nothing would ever end it.
        if (!complete)
            return stopCopies > 0;
        // Between the two limits it stays as it is
        return on ? *complete < std::max(offSources, onSources + 1) : *complete <= onSources;
    }
    /// "a, b c" -> {"a", "b c"}
    [[nodiscard]] static QStringList parseKeywords(const QString& list)
    {
        QStringList out;
        for (const QString& part : list.split(u',', Qt::SkipEmptyParts)) {
            if (const QString word = part.trimmed(); !word.isEmpty())
                out << word;
        }
        return out;
    }
    [[nodiscard]] bool nameMatches(const QString& fileName) const
    {
        return keywords.isEmpty() || std::ranges::any_of(keywords, [&fileName](const QString& word) {
            return fileName.contains(word, Qt::CaseInsensitive);
        });
    }
    [[nodiscard]] bool stopped(double copies) const { return stopCopies > 0 && copies >= double(stopCopies); }
};

} // namespace eMule
