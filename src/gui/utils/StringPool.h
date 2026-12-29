#pragma once

/// @file StringPool.h
/// @brief One buffer for equal strings that many list rows repeat (folders, hosts, types).

#include <QSet>
#include <QString>

#include <algorithm>

namespace eMule {

class StringPool {
public:
    /// @p s, or the equal string of an earlier call: rows then share its buffer.
    [[nodiscard]] QString share(const QString& s)
    {
        if (s.isEmpty())
            return {};
        if (const auto it = m_strings.constFind(s); it != m_strings.cend())
            return *it;
        if (m_strings.size() >= m_pruneAt) {
            // held by the pool alone: no row has it any more
            m_strings.removeIf([](const QString& held) { return held.isDetached(); });
            m_pruneAt = std::max<qsizetype>(kMinPrune, m_strings.size() * 2);
        }
        return *m_strings.insert(s);
    }

private:
    static constexpr qsizetype kMinPrune = 1024;

    QSet<QString> m_strings;
    qsizetype m_pruneAt = kMinPrune;
};

} // namespace eMule
