#include "pch.h"
/// @file GuardedNetworkAccessManager.cpp
/// @brief The parent of every QNetworkAccessManager here: proxy, bound interface, kill switch.

#include "net/GuardedNetworkAccessManager.h"
#include "net/BindAddress.h"
#include "net/PinnedRelay.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"

#include <QNetworkProxyFactory>

namespace eMule {

namespace {

// the GUI has no watchdog that follows the interfaces
constexpr int kMaxBindAgeMs = 5'000;

/// Asked at each request and redirect hop: a changed setting applies to the next one.
class RouteFactory : public QNetworkProxyFactory {
public:
    explicit RouteFactory(GuardedNetworkAccessManager& nam) : m_nam(nam) {}
    QList<QNetworkProxy> queryProxy(const QNetworkProxyQuery& query) override
    {
        return {m_nam.routeFor(query.peerHostName())};
    }

private:
    GuardedNetworkAccessManager& m_nam;
};

} // namespace

GuardedNetworkAccessManager::GuardedNetworkAccessManager(QObject* parent, Route route)
    : QNetworkAccessManager(parent)
    , m_route(route)
{
    setProxyFactory(new RouteFactory(*this));   // owned by the manager
}

QNetworkProxy GuardedNetworkAccessManager::routeFor(const QString& host)
{
    if (bypassesProxy(host))
        return QNetworkProxy(QNetworkProxy::NoProxy);
    if (m_route == Route::Prefs) {
        if (const QNetworkProxy p = toNetworkProxy(thePrefs.proxySettings()); p.type() != QNetworkProxy::NoProxy)
            return p;
    }
    // blocked too: the relay refuses what would leave (a redirect, a LAN name that is none)
    if (!BindAddress::isConfigured())
        return QNetworkProxy(QNetworkProxy::NoProxy);
    if (!m_relay)
        m_relay = new PinnedRelay(this);
    return m_relay->proxy();
}

QNetworkReply* GuardedNetworkAccessManager::createRequest(Operation op, const QNetworkRequest& request,
                                                          QIODevice* outgoingData)
{
    BindAddress::refreshIfOlder(kMaxBindAgeMs);
    if (m_route == Route::Prefs && !BindAddress::outboundAllowed()) {
        return new HeldNetworkReply(op, request,
                                    QStringLiteral("Not sent: %1").arg(BindAddress::current().reason),
                                    this);
    }
    return QNetworkAccessManager::createRequest(op, request, outgoingData);
}

HeldNetworkReply::HeldNetworkReply(QNetworkAccessManager::Operation op, const QNetworkRequest& request,
                                   const QString& reason, QObject* parent)
    : QNetworkReply(parent)
{
    setOperation(op);
    setRequest(request);
    setUrl(request.url());
    open(QIODevice::ReadOnly);   // before setError(): opening clears the error text
    setError(QNetworkReply::NetworkSessionFailedError, reason);
    // Queued: callers connect their handlers after get() / post() returns.
    QMetaObject::invokeMethod(this, [this] {
        setFinished(true);
        emit errorOccurred(error());
        emit finished();
    }, Qt::QueuedConnection);
}

} // namespace eMule
