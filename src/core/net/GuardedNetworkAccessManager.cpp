#include "pch.h"
/// @file GuardedNetworkAccessManager.cpp
/// @brief The parent of every QNetworkAccessManager here: proxy, bound interface, kill switch.

#include "net/GuardedNetworkAccessManager.h"
#include "net/BindAddress.h"
#include "net/PinnedRelay.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"

#include <QMutex>
#include <QNetworkProxyFactory>
#include <QUrl>

#include <algorithm>

namespace eMule {

namespace {

// the GUI has no watchdog that follows the interfaces
constexpr int kMaxBindAgeMs = 5'000;

QMutex s_i2pMutex;
QNetworkProxy s_i2pProxy(QNetworkProxy::NoProxy);

/// an .i2p hop while no router runs: a closed loopback port, so Qt fails without a lookup
QNetworkProxy deadI2pRoute()
{
    return {QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), 1};
}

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

void GuardedNetworkAccessManager::setI2pProxy(const QNetworkProxy& proxy)
{
    QMutexLocker lock(&s_i2pMutex);
    s_i2pProxy = proxy;
}

QNetworkProxy GuardedNetworkAccessManager::i2pProxy()
{
    QMutexLocker lock(&s_i2pMutex);
    return s_i2pProxy;
}

bool GuardedNetworkAccessManager::isI2pHost(const QString& host)
{
    QStringView h(host);
    while (h.endsWith(u'.'))   // "x.i2p." names the same site
        h.chop(1);
    return h.endsWith(QLatin1StringView(".i2p"), Qt::CaseInsensitive);
}

int GuardedNetworkAccessManager::timeoutFor(const QUrl& url, int ms)
{
    return isI2pHost(url.host()) && ms > 0 ? std::max(ms, kI2pMinTimeoutMs) : ms;
}

QNetworkProxy GuardedNetworkAccessManager::routeFor(const QString& host)
{
    // before any other route: a clearnet proxy or resolver must never see the name.
    // Redirect hops too (a clearnet page sending to an .i2p one)
    if (isI2pHost(host)) {
        const QNetworkProxy p = i2pProxy();
        return p.type() == QNetworkProxy::NoProxy ? deadI2pRoute() : p;
    }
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
    if (isI2pHost(request.url().host()) && i2pProxy().type() == QNetworkProxy::NoProxy)
        return new HeldNetworkReply(op, request, QStringLiteral("Not sent: no I2P router runs for %1").arg(request.url().host()),
                                    this);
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
