#pragma once

/// @file RowStore.h
/// @brief The rows of a list as the core last sent them, kept up with its changes.

#include "controls/ClientListModel.h"
#include "controls/DownloadListModel.h"

#include <QHash>
#include <QSet>
#include <QCborArray>
#include <QCborMap>
#include <QList>
#include <QString>

#include <type_traits>
#include <utility>
#include <vector>

namespace eMule {

/// @p KeyMember: what names a row, as the reply's `removed` does.
template<class Row, auto KeyMember>
class RowStore {
public:
    using Key = std::remove_cvref_t<decltype(std::declval<Row>().*KeyMember)>;

    [[nodiscard]] const std::vector<Row>& rows() const { return m_rows; }
    /// For the next request; 0 asks for the whole list.
    [[nodiscard]] qint64 serial() const { return m_serial; }

    void clear()
    {
        m_rows.clear();
        m_index.clear();
        m_serial = 0;
    }

    /// One reply {serial, full, count, removed}, its rows parsed.
    bool apply(const QCborMap& reply, std::vector<Row> rows)
    {
        QList<Key> removed;
        for (const auto& key : reply.value(QStringLiteral("removed")).toArray()) {
            if constexpr (std::is_same_v<Key, QString>)
                removed << key.toString();
            else
                removed << static_cast<Key>(key.toInteger());
        }
        return apply(std::move(rows), removed, reply.value(QStringLiteral("full")).toBool(),
                     reply.value(QStringLiteral("serial")).toInteger(), reply.value(QStringLiteral("count")).toInteger());
    }

    /// The same in parts. @p count: rows the core has; another number here means a change
    /// was missed, so the next request asks for all. True: something differs from before.
    bool apply(std::vector<Row> rows, const QList<Key>& removed, bool full, qint64 serial, qint64 count)
    {
        bool changed = false;
        if (full) {
            changed = rows != m_rows;
            if (changed) {
                m_rows = std::move(rows);
                reindex();
            }
        } else {
            // removed first: a download removed and added again is in both
            changed = take(removed);
            for (Row& row : rows) {
                if (const auto it = m_index.constFind(row.*KeyMember); it == m_index.cend()) {
                    m_index.insert(row.*KeyMember, m_rows.size());
                    m_rows.push_back(std::move(row));
                    changed = true;
                } else if (Row& old = m_rows[it.value()]; old != row) {
                    old = std::move(row);
                    changed = true;
                }
            }
        }
        // A full list is all there is, whatever it counts to: never ask in a loop
        m_serial = full || qint64(m_rows.size()) == count ? serial : 0;
        return changed;
    }

private:
    bool take(const QList<Key>& removed)
    {
        QSet<Key> gone;
        for (const Key& key : removed)
            if (m_index.contains(key))
                gone.insert(key);
        if (gone.isEmpty())
            return false;
        std::erase_if(m_rows, [&gone](const Row& r) { return gone.contains(r.*KeyMember); });
        reindex();
        return true;
    }

    void reindex()
    {
        m_index.clear();
        m_index.reserve(static_cast<qsizetype>(m_rows.size()));
        for (size_t i = 0; i < m_rows.size(); ++i)
            m_index.insert(m_rows[i].*KeyMember, i);
    }

    std::vector<Row> m_rows;
    QHash<Key, size_t> m_index;   ///< key → place in m_rows
    qint64 m_serial = 0;
};

using DownloadRowStore = RowStore<DownloadRow, &DownloadRow::hash>;
using ClientRowStore = RowStore<ClientRow, &ClientRow::rowId>;

} // namespace eMule
