#pragma once

/// @file ForwardingListModel.h
/// @brief The Forwarding list of the Transfers window: what our ed3k node forwards for others
/// (hops.md §5), and our own paths. From GetEd3kForwarding.
///
/// Top rows: "My paths" (while there are any), then a row per neighbour of the give and take.
/// Below: the own paths, the paths that neighbour asked us for. Nothing of a path's content,
/// destination or owner: a hop does not know them or keeps them to itself (§6).

#include "utils/ClientIcons.h"
#include "utils/HostnameResolver.h"

#include <QAbstractItemModel>
#include <QCborMap>
#include <QString>

#include <cstdint>
#include <vector>

namespace eMule {

/// One path, of ours or through us.
struct ForwardPathRow {
    qint64 path = 0;
    QString name;            ///< own: "a1b2c3d4 → …"; through us: the next node, or the end
    QString status;
    qint64 streams = 0;
    qint64 speed = 0;
    qint64 out = 0;          ///< bytes away from the owner (through us)
    qint64 in = 0;           ///< bytes towards the owner
    qint64 age = -1;         ///< seconds; -1 not known
    [[nodiscard]] qint64 bytes() const { return out + in; }
};

/// A top row.
struct ForwardRow {
    bool own = false;        ///< "My paths"
    QString key;             ///< details key "ed3k:<node>"; "own"
    QString nodeId;
    QString name;
    QString software;
    QString addr;
    int port = 0;
    QString cc;
    BuddyRole buddy = BuddyRole::None;
    bool connected = false;
    bool waiting = false;    ///< held back by its rate
    qint64 paths = 0;
    qint64 streams = 0;
    qint64 speed = 0;
    qint64 given = 0;        ///< forwarded for it, 7 days
    qint64 taken = 0;        ///< it forwarded for us, 7 days
    qint64 limit = 0;        ///< bytes/s it may get; 0 no cap
    std::vector<ForwardPathRow> children;
};

class ForwardingListModel : public QAbstractItemModel {
    Q_OBJECT

public:
    enum Column { ColName = 0, ColStatus, ColPaths, ColStreams, ColSpeed, ColForwarded, ColForUs, ColLimit, ColAge,
                  ColSoftware, ColCountry, ColNodeId,
                  ColPeerIp,   ///< appended: keeps saved layouts
                  ColumnCount };

    explicit ForwardingListModel(QObject* parent = nullptr);

    /// "Resolve downloaders' hostnames" for the Peer IP column.
    void setResolveHostnames(bool enabled);

    /// A GetEd3kForwarding map. Rows that stay are updated in place; else the model resets.
    void setForwarding(const QCborMap& m);
    void clear();

    /// Neighbours in the list ("My paths" not counted).
    [[nodiscard]] int neighbourCount() const;
    /// "Forwarding: 3 paths of 2 neighbours, 12 KB/s, …" below the list.
    [[nodiscard]] QString summary() const;
    /// The top row of @p index or of its parent; nullptr: none.
    [[nodiscard]] const ForwardRow* rowAt(const QModelIndex& index) const;
    [[nodiscard]] QModelIndex indexOfKey(const QString& key) const;

    [[nodiscard]] QModelIndex index(int row, int column, const QModelIndex& parent = {}) const override;
    [[nodiscard]] QModelIndex parent(const QModelIndex& child) const override;
    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] int columnCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

private:
    [[nodiscard]] bool sameRows(const std::vector<ForwardRow>& rows) const;
    [[nodiscard]] QVariant rowData(const ForwardRow& r, int column, int role) const;
    [[nodiscard]] QVariant pathData(const ForwardRow& r, const ForwardPathRow& p, int column, int role) const;
    [[nodiscard]] QVariant peerIpData(const ForwardRow& r, int role) const;
    void refreshHostnames();
    void hostnameChanged(const QString& address);

    std::vector<ForwardRow> m_rows;
    QCborMap m_totals;
    bool m_running = false;
    bool m_forwarding = false;
    HostnameResolver m_resolver;
};

} // namespace eMule
