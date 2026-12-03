#pragma once

/// @file CandidateName.h
/// @brief Like names of one file on two networks: candidate files (Ed3kCandidates) and the
/// merged rows of a search (#300).

#include <QString>
#include <QStringList>

#include <cstdint>

namespace eMule {

/// Same extension, and 60 % of the shorter name's words in the other.
[[nodiscard]] bool candidateNameMatches(const QString& a, const QString& b);
/// The words of a name without its extension, normalised (NFKC, case folded).
[[nodiscard]] QStringList candidateWords(const QString& name);
/// Files below this are too easily equal in size by chance.
inline constexpr std::uint64_t kCandidateMinSize = 1024 * 1024;

} // namespace eMule
