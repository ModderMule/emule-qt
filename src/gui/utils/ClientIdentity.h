#pragma once

/// @file ClientIdentity.h
/// @brief What names a client row: shared by the source rows and the client lists.

#include <QCborMap>
#include <QString>

#include <algorithm>
#include <cstdint>

namespace eMule {

/// A client without a hello has no user hash: several such rows share the all-zero one (#370).
struct ClientIdentity {
    int64_t rowId = 0;    ///< the core's number of the client, 0 = none (ed3k and other networks' rows)
    QString userHash;
    QString detailsKey;   ///< GetClientDetails key while the hash is unknown, else empty

    /// GetClientDetails key.
    [[nodiscard]] const QString& requestKey() const { return detailsKey.isEmpty() ? userHash : detailsKey; }
    /// Unique in a list; stays when the hash gets known.
    [[nodiscard]] QString rowKey() const { return rowId != 0 ? u'#' + QString::number(rowId) : userHash; }

    /// An eD2K user hash, known: 32 hex, not all zero. Friends, chat, shared files and Unban need it.
    [[nodiscard]] bool hasUserHash() const
    {
        return userHash.size() == 32
            && std::ranges::all_of(userHash, [](QChar c) { return QStringView(u"0123456789abcdefABCDEF").contains(c); })
            && std::ranges::any_of(userHash, [](QChar c) { return c != u'0'; });
    }
    /// GetClientDetails answers for it: an eD2K client or an ed3k node, no HTTP source, no
    /// BitTorrent peer, news server, hoster or candidate file.
    [[nodiscard]] bool hasDetails() const
    {
        return !detailsKey.isEmpty() || hasUserHash()
            || (userHash.startsWith(QLatin1String("ed3k:")) && !userHash.startsWith(QLatin1String("ed3k:web:")));
    }

    void readIdentity(const QCborMap& m)
    {
        rowId      = m.value(QStringLiteral("rowId")).toInteger();
        userHash   = m.value(QStringLiteral("userHash")).toString();
        detailsKey = m.value(QStringLiteral("detailsKey")).toString();
    }

    [[nodiscard]] bool operator==(const ClientIdentity&) const = default;
};

} // namespace eMule
