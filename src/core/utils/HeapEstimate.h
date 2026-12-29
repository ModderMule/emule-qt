#pragma once

/// @file HeapEstimate.h
/// @brief What Statistics > Memory counts of strings and containers (estimates).

#include "utils/TimeUtils.h"

#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace eMule::HeapEstimate {

/// (named so that no kBlock of a caller hides it) Header of a Qt array and what malloc rounds up, on average
inline constexpr std::size_t kHeapBlock = 32;
/// Links, colour or hash of a std map/set node, with the rounding
inline constexpr std::size_t kHeapNode = 3 * sizeof(void*) + 16;

[[nodiscard]] inline std::size_t of(const QString& s)
{
    return s.capacity() <= 0 ? 0 : std::size_t(s.capacity()) * sizeof(QChar) + kHeapBlock;
}

[[nodiscard]] inline std::size_t of(const QByteArray& b)
{
    return b.capacity() <= 0 ? 0 : std::size_t(b.capacity()) + kHeapBlock;
}

[[nodiscard]] inline std::size_t of(const QStringList& l)
{
    std::size_t n = l.capacity() <= 0 ? 0 : std::size_t(l.capacity()) * sizeof(QString) + kHeapBlock;
    for (const QString& s : l)
        n += of(s);
    return n;
}

/// The table alone, not what its strings hold
template <typename K, typename V>
[[nodiscard]] std::size_t table(const QHash<K, V>& h)
{
    return std::size_t(h.size()) * (sizeof(K) + sizeof(V)) + std::size_t(h.capacity()) * 2;
}

template <typename K>
[[nodiscard]] std::size_t table(const QSet<K>& s)
{
    return std::size_t(s.size()) * sizeof(K) + std::size_t(s.capacity()) * 2;
}

/// What one consumer is made of, for the memory log: name, records, bytes.
struct Part {
    const char* name;
    std::size_t count = 0;
    std::size_t bytes = 0;
};
using Parts = std::vector<Part>;

[[nodiscard]] inline std::size_t total(const Parts& parts)
{
    std::size_t n = 0;
    for (const Part& p : parts)
        n += p.bytes;
    return n;
}

/// Remembers a walk over every record: statistics ask every few seconds.
class Cached {
public:
    template <typename Walk>
    [[nodiscard]] std::size_t get(Walk&& walk) const
    {
        const std::uint64_t now = getTickCount();
        if (!m_known || now - m_tick >= kKeepMs) {
            m_bytes = walk();
            m_tick = now;
            m_known = true;
        }
        return m_bytes;
    }

private:
    static constexpr std::uint64_t kKeepMs = 60 * 1000;
    mutable std::size_t m_bytes = 0;
    mutable std::uint64_t m_tick = 0;
    mutable bool m_known = false;
};

} // namespace eMule::HeapEstimate
