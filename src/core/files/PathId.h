#pragma once

/// @file PathId.h
/// @brief 16 bytes that stand for a path in the maps of the share, in place of the folded path.

#include <QHashFunctions>
#include <QRandomGenerator>
#include <QStringView>

#include <array>
#include <cstddef>
#include <cstdint>

namespace eMule {

/// Two hashes of SharedFileList::pathKey(), under seeds of this run: made as fast as the one
/// hash a QString key costs, and nobody can name files that collide. Never store it.
class PathId {
public:
    PathId() = default;
    /// @p pathKey cleaned and case-folded already.
    [[nodiscard]] static PathId of(QStringView pathKey) noexcept
    {
        static const std::array<quint64, 2> seeds{QRandomGenerator::system()->generate64(),
                                                  QRandomGenerator::system()->generate64()};
        PathId id;
        id.m_a = qHash(pathKey, static_cast<std::size_t>(seeds[0]));
        id.m_b = qHash(pathKey, static_cast<std::size_t>(seeds[1]));
        return id;
    }

    friend bool operator==(const PathId&, const PathId&) = default;
    friend std::size_t qHash(const PathId& id, std::size_t seed = 0) noexcept { return id.m_a ^ seed; }

private:
    std::size_t m_a = 0;
    std::size_t m_b = 0;
};

} // namespace eMule
