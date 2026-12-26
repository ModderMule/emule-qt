#include "pch.h"
/// @file FriendListModel.cpp
/// @brief FriendListModel implementation.

#include "controls/FriendListModel.h"
#include "prefs/Preferences.h"
#include "utils/CountryFlags.h"
#include "app/SkinIcons.h"

#include <QCborMap>
#include <QIcon>

namespace eMule {

FriendListModel::FriendListModel(QObject* parent)
    : AbstractTableModel(parent)
{
}

QVariant FriendListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= static_cast<int>(m_rows.size()))
        return {};

    const auto& row = m_rows[static_cast<size_t>(index.row())];

    switch (role) {
    case Qt::DisplayRole:
        if (row.network == FriendNetwork::Ed3k) {
            // the ed3k marker; a friend without a name by its node
            const QString name = row.name.isEmpty() ? row.node.left(8) : row.name;
            return tr("%1 (ed3k)").arg(name);
        }
        if (row.name.isEmpty() && row.id.isEmpty())
            return QStringLiteral("%1:%2").arg(row.addr, QString::number(row.port));
        return row.name.isEmpty() ? row.hash : row.name;
    case Qt::DecorationRole:
        return CountryFlags::withFlag(baseIcon(row), row.cc);
    case Qt::ToolTipRole:
        if (row.network == FriendNetwork::Ed3k)
            return row.paired ? tr("Paired phone (qDonkey)")
                   : row.asking ? tr("ed3k friend, request pending")
                   : row.mutual ? tr("ed3k friend")
                                : tr("ed3k friend, not confirmed by the other side");
        return CountryFlags::tooltip(row.cc);
    default:
        return {};
    }
}

void FriendListModel::refreshFromCborArray(const QCborArray& arr)
{
    // was: beginResetModel(); m_rows.clear(); — the ed3k rows stay (replaceRows)
    std::vector<FriendRow> rows;
    rows.reserve(static_cast<size_t>(arr.size()));
    for (int i = 0; i < arr.size(); ++i) {
        const QCborMap m = arr[i].toMap();
        FriendRow row;
        row.hash       = m.value(QStringLiteral("hash")).toString();
        row.name       = m.value(QStringLiteral("name")).toString();
        row.ip         = m.value(QStringLiteral("ip")).toInteger();
        row.addr       = m.value(QStringLiteral("addr")).toString();
        row.cc         = m.value(QStringLiteral("cc")).toString();
        row.port       = static_cast<int>(m.value(QStringLiteral("port")).toInteger());
        row.lastSeen   = m.value(QStringLiteral("lastSeen")).toInteger();
        row.lastChatted = m.value(QStringLiteral("lastChatted")).toInteger();
        row.friendSlot = m.value(QStringLiteral("friendSlot")).toBool();
        row.kadID      = m.value(QStringLiteral("kadID")).toString();
        row.id         = row.hash;
        if (row.hash.isEmpty())   // added by IP: a key of its own, or rows and chats mix
            row.hash = addressKey(row.addr, row.port);
        rows.push_back(std::move(row));
    }
    replaceRows(FriendNetwork::Ed2k, std::move(rows));
}

void FriendListModel::refreshEd3k(const QCborArray& arr)
{
    std::vector<FriendRow> rows;
    rows.reserve(static_cast<size_t>(arr.size()));
    for (const QCborValue& v : arr) {
        const QCborMap m = v.toMap();
        FriendRow row;
        row.network  = FriendNetwork::Ed3k;
        row.id       = m.value(QStringLiteral("key")).toString();
        row.node     = m.value(QStringLiteral("node")).toString();
        row.hash     = ed3kKey(row.node);
        row.name     = m.value(QStringLiteral("name")).toString();
        row.addr     = m.value(QStringLiteral("addr")).toString();
        row.lastSeen = m.value(QStringLiteral("lastSeen")).toInteger();
        row.mutual   = m.value(QStringLiteral("mutual")).toBool();
        row.asking   = m.value(QStringLiteral("asking")).toBool();
        row.friendSlot = m.value(QStringLiteral("friendSlot")).toBool();
        row.paired   = m.value(QStringLiteral("paired")).toBool();
        rows.push_back(std::move(row));
    }
    replaceRows(FriendNetwork::Ed3k, std::move(rows));
}

QString FriendListModel::ed3kKey(const QString& nodeHex)
{
    return QStringLiteral("ed3k:") + nodeHex.toLower();
}

QString FriendListModel::ed3kNodeOf(const QString& key)
{
    return key.startsWith(QLatin1String("ed3k:")) ? key.mid(5) : QString();
}

QString FriendListModel::addressKey(const QString& addr, int port)
{
    return QStringLiteral("ip:%1|%2").arg(addr, QString::number(port));
}

bool FriendListModel::parseAddressKey(const QString& key, QString& addr, int& port)
{
    const qsizetype sep = key.lastIndexOf(u'|');
    if (!key.startsWith(QLatin1String("ip:")) || sep < 3)
        return false;
    addr = key.mid(3, sep - 3);
    port = key.mid(sep + 1).toInt();
    return true;
}

QString FriendListModel::currentKey(const QString& key) const
{
    QString addr;
    int port = 0;
    if (!parseAddressKey(key, addr, port) || findByHash(key) >= 0)
        return key;
    for (const FriendRow& r : m_rows) {
        if (r.network == FriendNetwork::Ed2k && !r.id.isEmpty() && r.addr == addr && r.port == port)
            return r.hash;
    }
    return key;
}

QIcon FriendListModel::baseIcon(const FriendRow& row)
{
    // Cached: withFlag() keys its composite cache on the base icon's cacheKey
    static const QIcon friends1(QStringLiteral(":/icons/Friends1.ico"));
    static const QIcon friends2(QStringLiteral(":/icons/Friends2.ico"));
    static const QIcon user = skinIcon(QStringLiteral(":/icons/User.ico"));
    if (thePrefs.useOriginalIcons()) {
        // Friends1 = no client, Friends2 = has client info (offline), Friends3 = connected.
        // Test the address string, not row.ip: the numeric form is 0 for an IPv6 friend,
        // which would show "no client info" for a friend we know perfectly well.
        if (!row.hasAddress() && row.kadID.isEmpty())
            return friends1;
        if (row.lastSeen > 0)
            return friends2;
        return friends1;
    }
    return user;
}

int FriendListModel::findByHash(const QString& hash) const
{
    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (m_rows[i].hash == hash)
            return static_cast<int>(i);
    }
    return -1;
}

void FriendListModel::replaceRows(FriendNetwork network, std::vector<FriendRow> rows)
{
    // was: reset; now keyed in place so a refresh can't swallow a double click
    std::vector<FriendRow> all = m_rows;
    std::erase_if(all, [network](const FriendRow& r) { return r.network == network; });
    if (network == FriendNetwork::Ed2k)
        all.insert(all.begin(), std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
    else
        all.insert(all.end(), std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
    syncRows(std::move(all), [](const FriendRow& r) { return r.hash; });
}

} // namespace eMule
