#pragma once

/// @file Ed3kCandidateSearch.h
/// @brief The searches of Ed3kCandidates over theApp's SearchList: open results, and internal
/// searches (SearchParams::internal, never shown) by the two longest words and the exact size.

#include "Ed3kCandidates.h"

#include <functional>

namespace eMule {
class SearchFile;
class SearchList;
} // namespace eMule

namespace eMule::ed3k {

/// How the .torrent or magnet of a torrent row is got later (the row is gone by then); empty:
/// not at all. The daemon has it (Meta API).
using CandidateTorrentFetch = std::function<std::function<void(std::function<void(QByteArray)>)>(const SearchFile&)>;

/// Ed3kCandidates::setSearch over @p list (outlives the search).
[[nodiscard]] Ed3kCandidates::Search candidateSearch(SearchList& list, CandidateTorrentFetch torrent);
/// The rows of @p list's search @p searchID that could be a candidate for @p q.
[[nodiscard]] Ed3kCandidates::Hits candidateHits(const SearchList& list, uint32 searchID, const Ed3kCandidates::Query& q,
                                                 const CandidateTorrentFetch& torrent);

} // namespace eMule::ed3k
