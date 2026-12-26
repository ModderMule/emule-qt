#pragma once

/// @file Ed3kRoomList.h
/// @brief Rooms of a serialised RoomList (room.md §5.1) and the built-in ones as rows. Qt Core
/// only, no ed3k engine: the phone app's chat-only mode (libs/qDonkey) compiles it too.

#include <QByteArrayView>
#include <QString>

#include <cstdint>
#include <vector>

namespace eMule::ed3k {

/// `listed` counts at most this long after the info was issued (§2.1)
inline constexpr std::uint64_t kRoomListedS = 30 * 24 * 3600;
/// A room list file (§5.1): its suffix, and how large it may be
inline constexpr char kRoomFileSuffix[] = ".ed3kroom";
inline constexpr std::uint64_t kRoomFileMax = 256 * 1024;

/// One listed room.
struct RoomListEntry {
    QString link;             ///< public: no `s`
    QString title;
    QString about;
    bool moderated = false;
    bool media = false;       ///< images and videos allowed
    std::uint64_t seq = 0;
    std::uint64_t until = 0;  ///< listed until (Unix)
    bool official = false;    ///< built in (OfficialRooms.h): always shown
    QString key;              ///< key and id of the link: the same room
};

/// The entries of a serialised RoomList the core checked (no checks here).
[[nodiscard]] std::vector<RoomListEntry> readRoomList(QByteArrayView list);
/// The built-in rooms, in their order.
[[nodiscard]] std::vector<RoomListEntry> officialRooms();
/// @p link with `dn` set to @p title; the other parameters as written.
[[nodiscard]] QString roomLinkWithName(const QString& link, const QString& title);

} // namespace eMule::ed3k
