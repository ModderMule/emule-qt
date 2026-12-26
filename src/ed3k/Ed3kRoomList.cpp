/// @file Ed3kRoomList.cpp
/// @brief Rooms of a serialised RoomList — implementation.

#include "Ed3kRoomList.h"

#include "Ed3kProto.h"

#include "utils/Base32.h"
#include "utils/OfficialRooms.h"

#include <QStringList>
#include <QUrl>

#include <algorithm>
#include <optional>
#include <utility>

namespace eMule::ed3k {

namespace {

QString textOf(QByteArrayView v)
{
    return QString::fromUtf8(v.data(), v.size());
}

/// Calls @p onBytes (field, value) and @p onInt (field, value); false: not framed.
template <typename B, typename I>
bool readMessage(QByteArrayView data, B onBytes, I onInt)
{
    Ed3kProtoReader r(data);
    while (!r.atEnd()) {
        std::uint32_t field = 0, wire = 0;
        if (!r.tag(field, wire))
            return false;
        if (wire == 2) {
            QByteArrayView v;
            if (!r.bytes(v))
                return false;
            onBytes(field, v);
        } else if (wire == 0) {
            std::uint64_t v = 0;
            if (!r.varint(v))
                return false;
            onInt(field, v);
        } else if (!r.skip(wire)) {
            return false;
        }
    }
    return true;
}

/// A RoomEntry (room.md §5.1) the core checked.
std::optional<RoomListEntry> readEntry(QByteArrayView entry)
{
    const auto noInt = [](std::uint32_t, std::uint64_t) {};
    QByteArrayView id, item, body, key, info;
    if (!readMessage(entry, [&](std::uint32_t f, QByteArrayView v) { f == 1 ? void(id = v) : f == 2 ? void(item = v) : void(); }, noInt)
        || !readMessage(item, [&](std::uint32_t f, QByteArrayView v) { f == 1 ? void(body = v) : f == 2 ? void(key = v) : void(); }, noInt)
        || !readMessage(body, [&](std::uint32_t f, QByteArrayView v) { if (f == 1) info = v; }, noInt)
        || id.isEmpty() || key.size() != 32 || info.isEmpty())
        return std::nullopt;
    RoomListEntry out;
    std::uint64_t issued = 0;
    const bool ok = readMessage(
        info,
        [&](std::uint32_t f, QByteArrayView v) {
            if (f == 3)
                out.title = textOf(v);
            else if (f == 4)
                out.about = textOf(v);
        },
        [&](std::uint32_t f, std::uint64_t v) {
            switch (f) {
            case 1: out.seq = v; break;
            case 2: issued = v; break;
            case 7: out.moderated = v != 0; break;
            case 9: out.media = v != 0; break;
            case 13: out.until = v; break;
            default: break;
            }
        });
    if (!ok)
        return std::nullopt;
    out.until = std::min(out.until, issued + kRoomListedS);   // §2.1
    out.title = out.title.simplified();
    out.key = QStringLiteral("key=%1&id=%2").arg(toBase32(key), toBase32(id));
    out.link = roomLinkWithName(QStringLiteral("ed3k:room?") + out.key, out.title);
    return out;
}

} // namespace

std::vector<RoomListEntry> readRoomList(QByteArrayView list)
{
    std::vector<RoomListEntry> out;
    (void)readMessage(
        list,
        [&](std::uint32_t f, QByteArrayView v) {
            if (f == 1)
                if (auto e = readEntry(v))
                    out.push_back(std::move(*e));
        },
        [](std::uint32_t, std::uint64_t) {});
    return out;
}

std::vector<RoomListEntry> officialRooms()
{
    std::vector<RoomListEntry> out;
    for (const OfficialRoom& r : kOfficialRooms) {
        RoomListEntry o;
        o.key = QString::fromLatin1(r.key);
        o.title = QString::fromUtf8(r.title);
        o.about = QString::fromUtf8(r.about);
        o.moderated = r.moderated;
        o.official = true;
        o.link = roomLinkWithName(QStringLiteral("ed3k:room?") + o.key, o.title);
        out.push_back(std::move(o));
    }
    return out;
}

QString roomLinkWithName(const QString& link, const QString& title)
{
    const QString name = title.trimmed();
    const qsizetype q = link.indexOf(QLatin1Char('?'));
    if (name.isEmpty() || q < 0)
        return link;
    // parameters kept as written (s among them); only dn replaced
    QStringList items;
    for (const QString& item : link.mid(q + 1).split(QLatin1Char('&'), Qt::SkipEmptyParts))
        if (!item.startsWith(QLatin1String("dn="), Qt::CaseInsensitive))
            items << item;
    items << QStringLiteral("dn=") + QString::fromLatin1(QUrl::toPercentEncoding(name));
    return link.left(q + 1) + items.join(QLatin1Char('&'));
}

} // namespace eMule::ed3k
