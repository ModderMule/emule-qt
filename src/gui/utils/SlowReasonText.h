#pragma once

/// @file SlowReasonText.h
/// @brief Words for why a download is slow (DownloadDiagnosis).

#include "utils/DownloadDiagnosis.h"

#include <QString>

namespace eMule {

/// One sentence for @p finding.
[[nodiscard]] QString slowReasonText(const SlowFinding& finding);

} // namespace eMule
