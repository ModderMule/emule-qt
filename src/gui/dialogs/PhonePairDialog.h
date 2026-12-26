#pragma once

/// @file PhonePairDialog.h
/// @brief Pairing code for the qDonkey phone app: a QR code and a qdonkey://pair link. It names the
///        core's ed3k key, never its address: the phone looks the core up in Kad (friend.md §2) and
///        reaches it over the ed3k tunnel (libs/qDonkey/docs/ed3k-tunnel.md). It can carry the user's
///        identity in ed3k rooms (core/utils/RoomIdentity.h), as many as the code has room for.

#include "dialogs/QrLinkDialog.h"

#include <QList>
#include <QString>
#include <QStringList>

class QCborArray;
class QCborMap;
class QLabel;
class QListWidget;
class QListWidgetItem;

namespace eMule {

class IpcClient;

/// From GetIpcIdentity [pair: true]
struct PhonePairTunnel {
    QString nodeId;         ///< 32 hex
    QString pairSecret;     ///< 32 hex, 10 min, one use
    QString friendLink;     ///< open ed3k:friend link: finds the core in Kad, as long as pairSecret
    QStringList seeds;      ///< Kad contacts the phone starts from, "<node hex>@ip:port"
    QStringList lan;        ///< the core's private "ip:port"s: a shortcut on the same network
    bool published = false; ///< the core can be found in Kad (it has an address or relay to tell)

    [[nodiscard]] static PhonePairTunnel fromIdentity(const QCborMap& identity);
    /// Enough for a pair link
    [[nodiscard]] bool isValid() const;
};

class PhonePairDialog : public QrLinkDialog {
    Q_OBJECT

public:
    using Tunnel = PhonePairTunnel;

    struct Room {
        QString title;
        QString code;           ///< RoomIdentity::toCode(), a secret
        bool isPrivate = false;
        bool anonymous = false; ///< joined under the anonymous key
        [[nodiscard]] bool checkedAtFirst() const { return !isPrivate && !anonymous; }
    };

    PhonePairDialog(const QString& token, const Tunnel& tunnel, const QList<Room>& rooms, QWidget* parent = nullptr);
    /// GetEd3kRooms rows with their ExportEd3kRoomIdentities codes, those checked at first ahead
    [[nodiscard]] static QList<Room> roomsOf(const QCborArray& rows, const QCborMap& identities);

    /// Asks the core for a pair secret and shows the code, or why there is none
    static void request(IpcClient* ipc, const QString& token, QWidget* parent);

    /// qdonkey://pair?n=&ps=&f=&s=&l=&t=&i= ; empty values left out
    [[nodiscard]] static QString pairLink(const QString& token, const Tunnel& tunnel, const QStringList& identities = {});
    /// At most @p max of @p seeds, both address families when there are both
    [[nodiscard]] static QStringList pickSeeds(const QStringList& seeds, int max);

private:
    void addRooms();
    void onRoomChanged(QListWidgetItem* item);
    [[nodiscard]] QStringList checkedCodes() const;

    QString m_token;
    Tunnel m_tunnel;
    QList<Room> m_rooms;
    QListWidget* m_list = nullptr;
    QLabel* m_full = nullptr;
};

} // namespace eMule
