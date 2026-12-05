#pragma once

/// @file SimilarNames.h
/// @brief File-name similarity for the Similar Files detail tab: one name against a
///        list, on demand. No index is kept (docs/emuleai-feature-requests.local.md).

#include <QString>
#include <QStringView>

#include <cstdint>
#include <vector>

namespace eMule::SimilarNames {

/// Lower case, extension dropped, every run of non-alphanumerics one space.
[[nodiscard]] QString normalize(QStringView name);

/// 0-100 over the two normalized names' character trigrams: mean of Dice and
/// containment (shared / smaller set).
[[nodiscard]] int score(QStringView a, QStringView b);

struct Match {
    std::size_t index = 0;   ///< into the names given to rank()
    int score = 0;
};

/// Names scoring at least @p minScore against @p query, best first, at most
/// @p maxResults. Thread-safe; meant for a worker thread.
[[nodiscard]] std::vector<Match> rank(QStringView query, const std::vector<QString>& names,
                                      int minScore, std::size_t maxResults);

} // namespace eMule::SimilarNames
