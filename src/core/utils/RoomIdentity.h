#pragma once

/// @file RoomIdentity.h
/// @brief A member's identity in one ed3k room (room.md §1.1: its member key) to carry to another
/// device: "ed3k:member?c=<code>", also in Pair Phone's link. An app format, not the spec's.
/// A secret: whoever has it posts as that member. Never logged.
/// Qt Core only: the phone app (libs/qDonkey) uses it too.

#include <QByteArray>
#include <QString>

#include <optional>

namespace eMule {

struct RoomIdentity {
    QString link;       ///< ed3k:room link; with `s` a secret of its own
    QByteArray seed;    ///< member key seed, 32 bytes
    QString nick;
    QString title;
    QByteArray admit;   ///< RoomItem of a closed or moderated room's admit, empty: none known

    [[nodiscard]] bool isPrivate() const;   ///< the link has a secret
    /// The room of @p link was made so that a room gateway can't read its posts (`s` of the
    /// second form: 0x02 + 32 bytes); false: an older private room, or a public one
    [[nodiscard]] static bool sealedFromGateway(const QString& link);
    [[nodiscard]] bool isValid() const;
    /// base64url of a CBOR array, no padding; empty when not valid
    [[nodiscard]] QString toCode() const;
    [[nodiscard]] static std::optional<RoomIdentity> fromCode(const QString& code);
    /// "ed3k:member?c=<code>"
    [[nodiscard]] QString toLink() const;
    /// Blanks and line breaks of a mail or chat are dropped
    [[nodiscard]] static std::optional<RoomIdentity> fromLink(const QString& text);
    [[nodiscard]] static bool isLink(const QString& text);
};

} // namespace eMule
