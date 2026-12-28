#pragma once

/// @file SourceSummary.h
/// @brief The source rows of a download (GetDownloadSources), summed: per network, and as facts
/// for the diagnosis. Pure.

#include "utils/DownloadDiagnosis.h"

#include <QCborArray>

namespace eMule::DownloadInsight {

/// One "network" row per network in @p rows, in the order they come: `net` (ed2k, ed3k, web,
/// torrent, usenet, hoster, cand:<net>), `sources`, `transferring`, `datarate`, `fileDown`, `candProven`.
[[nodiscard]] QCborArray networkRows(const QCborArray& rows);

/// What the source rows say; the rest of the facts is left as it is.
void addSourceFacts(DownloadFacts& facts, const QCborArray& rows);

} // namespace eMule::DownloadInsight
