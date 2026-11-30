#pragma once

/// @file ServerHashSearch.h
/// @brief One `ed2k::<hash>` search on the connected server, for the core's own use.

#include "utils/Types.h"

#include <QByteArray>
#include <QString>

#include <functional>

namespace eMule {

class SearchFile;
class SearchList;

/// Called with the row found so far (nullptr: none) on every change, and with @p over
/// once the search ended. True ends it early. Not called again after either.
using ServerHashVerdict = std::function<bool(const SearchFile* found, bool over)>;

/// Queued behind the user's server search, never cancelling it. Sending it does drop that
/// search's pending "more results" page (SearchQueue::pump). Returns a cancel, or nullptr
/// with @p error set when the search was refused (the verdict is not called then).
[[nodiscard]] std::function<void()> startServerHashSearch(SearchList& list, const QByteArray& hash,
                                                          uint64 size, ServerHashVerdict verdict,
                                                          QString* error = nullptr);

} // namespace eMule
