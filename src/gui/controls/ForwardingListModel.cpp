#include "pch.h"
/// @file ForwardingListModel.cpp
/// @brief The Forwarding list — implementation.

#include "controls/ForwardingListModel.h"

#include "utils/AddressSortKey.h"
#include "utils/CountryFlags.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QStringList>
#include <QTextDocument>

#include <algorithm>

namespace eMule {

namespace {

/// internalId of a top row; a path row holds its top row's number
constexpr quintptr kTop = ~quintptr(0);

QString sizeCell(qint64 bytes)
{
    return bytes > 0 ? formatByteSize(bytes) : QString{};
}

QString rateCell(qint64 bytesPerSec)
{
    return bytesPerSec > 0 ? formatByteRate(bytesPerSec) : QString{};
}

QString countCell(qint64 n)
{
    return n > 0 ? QString::number(n) : QString{};
}

} // namespace

ForwardingListModel::ForwardingListModel(QObject* parent)
    : QAbstractItemModel(parent)
{
    connect(&m_resolver, &HostnameResolver::resolved, this, &ForwardingListModel::hostnameChanged);
}

void ForwardingListModel::setResolveHostnames(bool enabled)
{
    if (m_resolver.enabled() == enabled)
        return;
    m_resolver.setEnabled(enabled);
    refreshHostnames();
    emit headerDataChanged(Qt::Horizontal, ColPeerIp, ColPeerIp);
    if (!m_rows.empty())
        emit dataChanged(index(0, ColPeerIp), index(int(m_rows.size()) - 1, ColPeerIp),
                         {Qt::DisplayRole, Qt::ToolTipRole, Qt::UserRole});
}

void ForwardingListModel::setForwarding(const QCborMap& m)
{
    m_running = m.value(QStringLiteral("running")).toBool();
    m_forwarding = m.value(QStringLiteral("forwarding")).toBool();
    m_totals = m.value(QStringLiteral("totals")).toMap();

    std::vector<ForwardRow> rows;
    if (const QCborArray own = m.value(QStringLiteral("own")).toArray(); !own.isEmpty()) {
        ForwardRow r;
        r.own = true;
        r.key = QStringLiteral("own");
        r.name = tr("My paths");
        r.paths = own.size();
        for (const auto& v : own) {
            const QCborMap p = v.toMap();
            ForwardPathRow c;
            c.path = p.value(QStringLiteral("path")).toInteger();
            QStringList hops;
            for (const auto& h : p.value(QStringLiteral("hops")).toArray())
                hops << h.toString();
            c.name = hops.join(QStringLiteral(" → "));
            if (!p.value(QStringLiteral("built")).toBool())
                c.status = tr("Building (%1 of %2)").arg(p.value(QStringLiteral("answered")).toInteger()).arg(hops.size());
            else
                c.status = p.value(QStringLiteral("gate")).toBool() ? tr("Open, with a gate") : tr("Open");
            c.streams = p.value(QStringLiteral("streams")).toInteger();
            c.speed = p.value(QStringLiteral("speed")).toInteger();
            r.streams += c.streams;
            r.speed += c.speed;
            r.children.push_back(std::move(c));
        }
        rows.push_back(std::move(r));
    }
    for (const auto& v : m.value(QStringLiteral("neighbours")).toArray()) {
        const QCborMap n = v.toMap();
        ForwardRow r;
        r.nodeId = n.value(QStringLiteral("userHash")).toString();
        r.key = QStringLiteral("ed3k:") + r.nodeId;
        r.name = n.value(QStringLiteral("userName")).toString();
        r.software = n.value(QStringLiteral("software")).toString();
        r.addr = n.value(QStringLiteral("addr")).toString();
        r.port = int(n.value(QStringLiteral("port")).toInteger());
        r.cc = n.value(QStringLiteral("cc")).toString();
        r.buddy = buddyRoleOf(n.value(QStringLiteral("buddy")).toString());
        r.connected = n.value(QStringLiteral("isConnected")).toBool();
        r.waiting = n.value(QStringLiteral("waiting")).toBool();
        r.paths = n.value(QStringLiteral("paths")).toInteger();
        r.streams = n.value(QStringLiteral("streams")).toInteger();
        r.speed = n.value(QStringLiteral("speed")).toInteger();
        r.given = n.value(QStringLiteral("given")).toInteger();
        r.taken = n.value(QStringLiteral("taken")).toInteger();
        r.limit = n.value(QStringLiteral("limit")).toInteger();
        for (const auto& pv : n.value(QStringLiteral("forwarded")).toArray()) {
            const QCborMap p = pv.toMap();
            ForwardPathRow c;
            c.path = p.value(QStringLiteral("path")).toInteger();
            const QString role = p.value(QStringLiteral("role")).toString();
            const QString next = p.value(QStringLiteral("next")).toString();
            const QString nextName = p.value(QStringLiteral("nextName")).toString();
            if (!next.isEmpty())
                c.name = nextName.isEmpty() || nextName == next ? tr("To %1").arg(next)
                                                               : tr("To %1 (%2)").arg(nextName, next);
            else
                c.name = role.isEmpty() ? tr("Being built") : tr("Ends here");
            if (!p.value(QStringLiteral("open")).toBool())
                c.status = tr("Building");
            else if (role == QLatin1String("gate"))
                c.status = tr("Last hop, gate");
            else
                c.status = role == QLatin1String("last") ? tr("Last hop") : tr("Middle hop");
            c.streams = p.value(QStringLiteral("streams")).toInteger();
            c.speed = p.value(QStringLiteral("speed")).toInteger();
            c.out = p.value(QStringLiteral("out")).toInteger();
            c.in = p.value(QStringLiteral("in")).toInteger();
            c.age = p.value(QStringLiteral("age")).toInteger(-1);
            r.children.push_back(std::move(c));
        }
        rows.push_back(std::move(r));
    }

    if (!sameRows(rows)) {
        beginResetModel();
        m_rows = std::move(rows);
        endResetModel();
        refreshHostnames();
        return;
    }
    m_rows = std::move(rows);
    refreshHostnames();
    if (m_rows.empty())
        return;
    emit dataChanged(index(0, 0), index(int(m_rows.size()) - 1, ColumnCount - 1));
    for (int i = 0; i < int(m_rows.size()); ++i)
        if (const int n = int(m_rows[size_t(i)].children.size()); n > 0) {
            const QModelIndex top = index(i, 0);
            emit dataChanged(index(0, 0, top), index(n - 1, ColumnCount - 1, top));
        }
}

void ForwardingListModel::clear()
{
    setForwarding({});
}

int ForwardingListModel::neighbourCount() const
{
    return int(std::ranges::count(m_rows, false, &ForwardRow::own));
}

QString ForwardingListModel::summary() const
{
    if (!m_running || !m_forwarding)
        return tr("Forwarding: off (turn it on in Options > ed3k > General > Hiding)");
    const auto total = [this](QLatin1StringView key) { return m_totals.value(key).toInteger(); };
    return tr("Forwarding: %1 path(s), %2, total %3, refused %4")
        .arg(QString::number(total(QLatin1StringView("paths"))), formatByteRate(total(QLatin1StringView("speed"))),
             formatByteSize(total(QLatin1StringView("bytes"))), QString::number(total(QLatin1StringView("refused"))));
}

const ForwardRow* ForwardingListModel::rowAt(const QModelIndex& index) const
{
    if (!index.isValid())
        return nullptr;
    const size_t i = index.internalId() == kTop ? size_t(index.row()) : size_t(index.internalId());
    return i < m_rows.size() ? &m_rows[i] : nullptr;
}

QModelIndex ForwardingListModel::indexOfKey(const QString& key) const
{
    const auto it = std::ranges::find(m_rows, key, &ForwardRow::key);
    return it == m_rows.end() ? QModelIndex() : index(int(it - m_rows.begin()), 0);
}

QModelIndex ForwardingListModel::index(int row, int column, const QModelIndex& parent) const
{
    if (!hasIndex(row, column, parent))
        return {};
    return createIndex(row, column, parent.isValid() ? quintptr(parent.row()) : kTop);
}

QModelIndex ForwardingListModel::parent(const QModelIndex& child) const
{
    if (!child.isValid() || child.internalId() == kTop)
        return {};
    return createIndex(int(child.internalId()), 0, kTop);
}

int ForwardingListModel::rowCount(const QModelIndex& parent) const
{
    if (!parent.isValid())
        return int(m_rows.size());
    if (parent.internalId() != kTop || parent.column() > 0 || size_t(parent.row()) >= m_rows.size())
        return 0;
    return int(m_rows[size_t(parent.row())].children.size());
}

int ForwardingListModel::columnCount(const QModelIndex&) const
{
    return ColumnCount;
}

QVariant ForwardingListModel::data(const QModelIndex& index, int role) const
{
    const ForwardRow* r = rowAt(index);
    if (!r)
        return {};
    if (role == Qt::TextAlignmentRole) {
        const bool right = index.column() >= ColPaths && index.column() <= ColAge;
        return static_cast<int>((right ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    }
    if (index.internalId() == kTop && index.column() == ColPeerIp)
        return peerIpData(*r, role);
    if (index.internalId() == kTop)
        return rowData(*r, index.column(), role);
    const auto row = size_t(index.row());
    return row < r->children.size() ? pathData(*r, r->children[row], index.column(), role) : QVariant();
}

QVariant ForwardingListModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal)
        return {};
    if (role == Qt::ToolTipRole) {
        switch (section) {
        case ColForwarded: return tr("Bytes forwarded for this node in the last 7 days; of a path: since it was opened. "
                                     "Lost with a restart of the core.");
        case ColForUs:     return tr("Bytes this node forwarded for us in the last 7 days. It earns a larger share of our upload.");
        case ColLimit:     return tr("The upload this node may get now: the base rate, plus what it earned. "
                                     "Empty without an upload limit.");
        default:           return {};
        }
    }
    if (role != Qt::DisplayRole)
        return {};
    switch (section) {
    case ColPeerIp:    return m_resolver.enabled() ? tr("Hostname / IP") : tr("Peer IP");
    case ColName:      return tr("User Name");
    case ColStatus:    return tr("Status");
    case ColPaths:     return tr("Paths");
    case ColStreams:   return tr("Streams");
    case ColSpeed:     return tr("Speed");
    case ColForwarded: return tr("Forwarded");
    case ColForUs:     return tr("Forwarded for Us");
    case ColLimit:     return tr("Limit");
    case ColAge:       return tr("Age");
    case ColSoftware:  return tr("Software");
    case ColCountry:   return tr("Country");
    case ColNodeId:    return tr("Node ID");
    default:           return {};
    }
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool ForwardingListModel::sameRows(const std::vector<ForwardRow>& rows) const
{
    return std::ranges::equal(m_rows, rows, [](const ForwardRow& a, const ForwardRow& b) {
        return a.key == b.key
            && std::ranges::equal(a.children, b.children, {}, &ForwardPathRow::path, &ForwardPathRow::path);
    });
}

QVariant ForwardingListModel::rowData(const ForwardRow& r, int column, int role) const
{
    if (role == Qt::DecorationRole && column == ColName) {
        if (r.own)
            return ed3kClientIcon(true);
        return CountryFlags::withFlag(withBuddyIcon(ed3kClientIcon(), r.buddy), r.cc);
    }
    if (role == Qt::ToolTipRole && column == ColName) {
        if (r.own)
            return tr("The paths our own anonymous traffic takes: first hop first");
        QStringList lines{r.name};
        if (r.buddy != BuddyRole::None)
            lines << buddyText(r.buddy, true);
        if (!r.addr.isEmpty())
            lines << r.addr;
        if (!r.cc.isEmpty())
            lines << CountryFlags::tooltip(r.cc);
        const QString text = lines.join(u'\n');
        // the name is the peer's: never its markup
        return Qt::mightBeRichText(text) ? Qt::convertFromPlainText(text) : text;
    }
    if (role == Qt::DisplayRole) {
        switch (column) {
        case ColName:      return r.name;
        case ColStatus:    return r.own             ? QString{}
                                : !r.connected      ? tr("Not connected")
                                : r.waiting         ? tr("Held back by its limit")
                                : r.speed > 0       ? tr("Forwarding")
                                                    : tr("Idle");
        case ColPaths:     return countCell(r.paths);
        case ColStreams:   return countCell(r.streams);
        case ColSpeed:     return rateCell(r.speed);
        case ColForwarded: return sizeCell(r.given);
        case ColForUs:     return sizeCell(r.taken);
        case ColLimit:     return rateCell(r.limit);
        case ColSoftware:  return r.software;
        case ColCountry:   return r.own ? QString{} : CountryFlags::columnText(r.cc);
        case ColNodeId:    return r.nodeId;
        default:           return {};
        }
    }
    if (role == Qt::UserRole) {
        switch (column) {
        case ColName:      return r.name;
        case ColStatus:    return rowData(r, column, Qt::DisplayRole);
        case ColPaths:     return r.paths;
        case ColStreams:   return r.streams;
        case ColSpeed:     return r.speed;
        case ColForwarded: return r.given;
        case ColForUs:     return r.taken;
        case ColLimit:     return r.limit;
        case ColAge:       return qint64(-1);
        case ColSoftware:  return r.software;
        case ColCountry:   return CountryFlags::sortKey(r.cc);
        case ColNodeId:    return r.nodeId;
        default:           return {};
        }
    }
    return {};
}

QVariant ForwardingListModel::pathData(const ForwardRow& r, const ForwardPathRow& p, int column, int role) const
{
    if (role == Qt::ToolTipRole && column == ColForwarded && !r.own)
        return tr("Away from the neighbour: %1\nTowards it: %2").arg(formatByteSize(p.out), formatByteSize(p.in));
    if (role == Qt::DisplayRole) {
        switch (column) {
        case ColName:      return p.name;
        case ColStatus:    return p.status;
        case ColStreams:   return countCell(p.streams);
        case ColSpeed:     return rateCell(p.speed);
        case ColForwarded: return sizeCell(p.bytes());
        case ColAge:       return p.age >= 0 ? formatSecondsHM(p.age) : QString{};
        default:           return {};
        }
    }
    if (role == Qt::UserRole) {
        switch (column) {
        case ColName:      return p.name;
        case ColStatus:    return p.status;
        case ColStreams:   return p.streams;
        case ColSpeed:     return p.speed;
        case ColForwarded: return p.bytes();
        case ColAge:       return p.age;
        default:           return {};
        }
    }
    return {};
}

QVariant ForwardingListModel::peerIpData(const ForwardRow& r, int role) const
{
    if (r.own)
        return {};
    if (role == Qt::DisplayRole || role == Qt::ToolTipRole) {
        if (r.addr.isEmpty())
            return tr("Unknown");
        const auto port = uint16_t(r.port);
        return role == Qt::DisplayRole ? m_resolver.endpointText(r.addr, port) : m_resolver.toolTip(r.addr, port);
    }
    if (role == Qt::UserRole)
        return m_resolver.displayText(r.addr, addressSortKey(r.addr, uint16_t(r.port)));
    return {};
}

void ForwardingListModel::refreshHostnames()
{
    // results stay while listed: no lookup again on every poll
    QSet<QString> listed;
    QStringList candidates;
    for (const auto& r : m_rows)
        if (!r.own && !r.addr.isEmpty()) {
            listed.insert(r.addr);
            candidates.append(r.addr);
        }
    m_resolver.sync(listed, candidates);
}

void ForwardingListModel::hostnameChanged(const QString& address)
{
    for (int row = 0; row < int(m_rows.size()); ++row)
        if (m_rows[size_t(row)].addr == address)
            emit dataChanged(index(row, ColPeerIp), index(row, ColPeerIp),
                             {Qt::DisplayRole, Qt::ToolTipRole, Qt::UserRole});
}

} // namespace eMule
