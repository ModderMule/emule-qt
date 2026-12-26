#pragma once

/// @file DownloadInfoRows.h
/// @brief The child rows of a download that are no source: a line per network, the lookup on
/// other networks, candidate files that were another file (daemon: DownloadInsight::withInfo).

#include "controls/DownloadListModel.h"

#include <QCborMap>

#include <optional>

namespace eMule {

/// The row of an `info` entry of GetDownloadSources; nullopt: a source, or unknown.
[[nodiscard]] std::optional<SourceRow> downloadInfoRow(const QCborMap& m);

} // namespace eMule
