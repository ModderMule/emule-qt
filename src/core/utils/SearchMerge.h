#pragma once

/// @file SearchMerge.h
/// @brief "Merge networks" of a search: which rows are one file on several networks (#300).
/// Used by the desktop's result list and the phone app (libs/qDonkey); Qt Core only.

#include <QList>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <vector>

namespace eMule {

/// What the merge needs to know of a result row.
struct SearchMergeRow {
    enum class Kind { Ed2k, Ed3k, Torrent, Other };   ///< Other: never merged
    Kind kind = Kind::Other;
    std::int64_t size = 0;
    QString name;
    QStringList otherNames;   ///< more names of the same row
    QString md4;              ///< eD2K: the hash; ed3k: its `ed2k` alias, empty: unknown or a folder
    bool target = true;       ///< rows of its size may go into it (false: a file listed inside a folder)
};

/// For each row the index of the row it goes into, -1: a row of its own. Torrents go into ed3k or
/// eD2K rows, eD2K rows into the ed3k row of their MD4 or one whose MD4 is unknown: same size,
/// and without the MD4 a like name.
[[nodiscard]] std::vector<int> mergeSearchRows(const std::vector<SearchMergeRow>& rows, bool withEd2k, bool withTorrents);

} // namespace eMule
