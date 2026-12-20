#pragma once

/// @file RowDelta.h
/// @brief Only the changed rows of a list, per client connection.

#include "utils/RowSerial.h"
#include "utils/Types.h"

#include <QCborArray>
#include <QCborMap>
#include <QHash>

#include <deque>
#include <utility>

namespace eMule {

/// Which quiet rows are due: each one within kRefreshMs, for a change nobody noticed.
class RefreshTurn {
public:
    static constexpr qint64 kRefreshMs = 60'000;
    static constexpr qint64 kSlots = 1 << 16;

    /// To @p nowMs (monotonic). False: the last turn is too long ago, all rows are due.
    bool advance(qint64 nowMs)
    {
        const bool ok = m_lastMs >= 0 && nowMs >= m_lastMs && nowMs - m_lastMs < kRefreshMs;
        m_first = ok ? slotAt(m_lastMs) : 0;
        m_count = ok ? slotAt(nowMs) - m_first : kSlots;
        m_lastMs = nowMs;
        return ok;
    }
    /// @p slot: 0 to kSlots - 1, always the same for a row
    [[nodiscard]] bool isDue(qint64 slot) const { return ((slot - m_first) % kSlots + kSlots) % kSlots < m_count; }

private:
    static qint64 slotAt(qint64 ms) { return ms * kSlots / kRefreshMs; }

    qint64 m_lastMs = -1;   ///< -1 none
    qint64 m_first = 0;
    qint64 m_count = kSlots;
};

/// For lists without a change counter of their own: the caller gives each row a stamp that
/// differs once the row does (a serial, a hash of what it shows). Sends rather too much:
/// changed rows, busy ones and once more after, the others in turn (RefreshTurn).
/// begin(), wants() per row, end().
template<class Key>
class RowDelta {
public:
    /// @p since: serial of the client's last reply, 0 = none.
    void begin(uint64 since, qint64 nowMs)
    {
        m_since = since;
        m_serial = RowSerial::next();
        ++m_round;
        m_count = 0;
        const bool inTurn = m_turn.advance(nowMs);
        m_full = !inTurn || since == 0 || since < m_knownFrom || since >= m_serial || m_epoch != RowSerial::epoch();
        if (m_full) {
            m_epoch = RowSerial::epoch();
            m_knownFrom = m_serial;
            m_removed.clear();
        }
    }

    /// True: the row goes into the reply.
    bool wants(const Key& key, size_t stamp, bool busy = false)
    {
        ++m_count;
        const auto it = m_seen.find(key);
        if (it == m_seen.end()) {
            m_seen.insert(key, Seen{stamp, m_serial, m_round, busy});
            return true;
        }
        Seen& s = it.value();
        if (m_full || busy || s.busy || s.stamp != stamp || m_turn.isDue(qint64(qHash(key, 0) % size_t(RefreshTurn::kSlots))))
            s.sentAt = m_serial;
        s.stamp = stamp;
        s.busy = busy;
        s.round = m_round;
        // since: also the rows of a reply that got lost
        return m_full || s.sentAt > m_since;
    }

    /// {serial, full, count, rows, removed: [key]}
    [[nodiscard]] QCborMap end(const QCborArray& rows)
    {
        for (auto it = m_seen.begin(); it != m_seen.end();) {
            if (it->round == m_round) {
                ++it;
                continue;
            }
            if (!m_full)
                m_removed.emplace_back(m_serial, it.key());
            it = m_seen.erase(it);
        }
        QCborArray gone;
        for (const auto& [serial, key] : m_removed)
            if (serial > m_since)
                gone.append(key);
        while (m_removed.size() > kMaxRemoved) {
            m_knownFrom = m_removed.front().first;
            m_removed.pop_front();
        }
        return QCborMap{{QStringLiteral("serial"), static_cast<qint64>(m_serial)},
                        {QStringLiteral("full"), m_full},
                        {QStringLiteral("count"), m_count},
                        {QStringLiteral("rows"), rows},
                        {QStringLiteral("removed"), gone}};
    }

private:
    static constexpr size_t kMaxRemoved = 4096;

    struct Seen {
        size_t stamp = 0;
        uint64 sentAt = 0;   ///< serial of the last reply that had to carry it
        quint32 round = 0;
        bool busy = false;
    };

    QHash<Key, Seen> m_seen;
    std::deque<std::pair<uint64, Key>> m_removed;   ///< oldest first, complete after m_knownFrom
    RefreshTurn m_turn;
    uint64 m_knownFrom = 0;
    uint64 m_serial = 0;
    uint64 m_since = 0;
    uint64 m_epoch = 0;
    qint64 m_count = 0;
    quint32 m_round = 0;
    bool m_full = true;
};

} // namespace eMule
