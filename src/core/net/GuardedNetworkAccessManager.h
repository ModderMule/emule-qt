#pragma once

/// @file GuardedNetworkAccessManager.h
/// @brief The parent of every QNetworkAccessManager here: proxy, bound interface, kill switch.
///
/// Route per request and redirect hop: the Proxy page's proxy (report 34); else, with an
/// interface selected (BindAddress.h), that interface through a PinnedRelay; else direct.
/// Loopback / LAN hosts always go direct. While the selected interface is gone every request
/// fails at once with a clear error. A *.i2p host only through the I2P router's HTTP proxy
/// (setI2pProxy); none set = not sent (no DNS lookup of the name).
///
/// An explicit setProxy() / setProxyFactory() replaces the route: only for a test of a given
/// proxy. Never a plain QNetworkAccessManager for a request that leaves the machine.

#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>

namespace eMule {

class PinnedRelay;

class GuardedNetworkAccessManager : public QNetworkAccessManager {
    Q_OBJECT

public:
    enum class Route {
        Prefs,      ///< proxy, else the bound interface
        OwnService  ///< the user's own box (Sonarr, Gluetun): no proxy; a LAN host also while blocked
    };

    explicit GuardedNetworkAccessManager(QObject* parent = nullptr, Route route = Route::Prefs);

    /// The proxy a request to @p host takes now.
    [[nodiscard]] QNetworkProxy routeFor(const QString& host);

    /// Any thread: the HTTP proxy of the I2P router for *.i2p hosts; NoProxy = none runs.
    static void setI2pProxy(const QNetworkProxy& proxy);
    [[nodiscard]] static QNetworkProxy i2pProxy();
    /// @p host is an I2P name (*.i2p, *.b32.i2p)
    [[nodiscard]] static bool isI2pHost(const QString& host);
    /// a first .i2p request waits for a lease set lookup and tunnels: at least this stall
    static constexpr int kI2pMinTimeoutMs = 120'000;
    /// @p ms, raised to kI2pMinTimeoutMs for an .i2p @p url
    [[nodiscard]] static int timeoutFor(const QUrl& url, int ms);

protected:
    QNetworkReply* createRequest(Operation op, const QNetworkRequest& request,
                                 QIODevice* outgoingData = nullptr) override;

private:
    Route m_route;
    PinnedRelay* m_relay = nullptr;
};

/// The reply of a request that was not sent.
class HeldNetworkReply : public QNetworkReply {
    Q_OBJECT

public:
    HeldNetworkReply(QNetworkAccessManager::Operation op, const QNetworkRequest& request,
                     const QString& reason, QObject* parent);

    void abort() override {}

protected:
    qint64 readData(char*, qint64) override { return -1; }
};

} // namespace eMule
