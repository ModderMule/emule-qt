#pragma once

/// @file PhonePairDialog.h
/// @brief Pairing code for the qDonkey phone app: a QR code and a qdonkey://pair link. It names the
///        core's ed3k key, never its address: the phone looks the core up in Kad (friend.md §2) and
///        reaches it over the ed3k tunnel (libs/qDonkey/docs/ed3k-tunnel.md).

#include "dialogs/RememberedSizeDialog.h"

#include <QString>
#include <QStringList>

class QCborMap;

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

class PhonePairDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    using Tunnel = PhonePairTunnel;

    PhonePairDialog(const QString& token, const Tunnel& tunnel, QWidget* parent = nullptr);

    /// Asks the core for a pair secret and shows the code, or why there is none
    static void request(IpcClient* ipc, const QString& token, QWidget* parent);

    /// qdonkey://pair?n=&ps=&f=&s=&l=&t= ; empty values left out
    [[nodiscard]] static QString pairLink(const QString& token, const Tunnel& tunnel);
    /// At most @p max of @p seeds, both address families when there are both
    [[nodiscard]] static QStringList pickSeeds(const QStringList& seeds, int max);
};

} // namespace eMule
