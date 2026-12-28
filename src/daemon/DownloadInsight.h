#pragma once

/// @file DownloadInsight.h
/// @brief What feeds a download, over every network: its source rows (GetDownloadSources), a
/// summary row per network, the lookup on other networks, and why it is slow (GetDownloadInsight).
///
/// Key of a download: an MD4 (32 hex digits), an ed3k root (64) or a job "<tag>|<owner>"
/// (SingleTransfer::keyOf).

#include "SourceSummary.h"

#include <QCborArray>
#include <QCborMap>
#include <QString>

#include <optional>

namespace eMule::DownloadInsight {

/// The source rows of download @p key; nullopt: @p code (400, 404, 503) says why.
[[nodiscard]] std::optional<QCborArray> sourcesOf(const QString& key, int& code);

/// @p rows with the rows that are no source (`info`): "network" per network when there are
/// several, then "lookup" and "dropped" (Ed3kBridge::candidateInfoRows).
[[nodiscard]] QCborArray withInfo(const QString& key, QCborArray rows);

/// GetDownloadInsight: {name, reasons: [[reason, n, of]], rows: [info rows],
/// firewalled: FirewalledNet bits, eD2K and ed3k downloads only}; nullopt: no such download.
[[nodiscard]] std::optional<QCborMap> insightOf(const QString& key);

} // namespace eMule::DownloadInsight
