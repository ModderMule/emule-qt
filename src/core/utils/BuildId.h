#pragma once

/// @file BuildId.h
/// @brief Identity of the running executable, for crash and stall reports.

#include <QString>

namespace eMule {

/// Linux: the GNU build-id of the main executable (matches its split <name>.debug);
/// macOS: the LC_UUID (matches its dSYM). Hex, empty when there is none (Windows:
/// the PDB is matched by the minidump itself).
[[nodiscard]] QString executableBuildId();

} // namespace eMule
