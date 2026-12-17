#include "pch.h"
/// @file HostCountryResolver.cpp
/// @brief Cached async hostname → country lookup.

#include "geo/HostCountryResolver.h"
#include "geo/CdnRanges.h"
#include "geo/IP2Country.h"
#include "net/DohResolver.h"
#include "net/GuardedNetworkAccessManager.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QHostAddress>
#include <QHostInfo>
#include <QPointer>
#include <QSet>
#include <QThread>
#include <QTimer>

#include <memory>

namespace eMule {

namespace {

constexpr qint64 kCacheTtlSecs = 60 * 60;
constexpr int kTimeoutMs = 5000;
constexpr int kProxyTimeoutMs = 9000;
constexpr qint64 kMissTtlSecs = 10 * 60;

struct CacheEntry {
    QString code;
    qint64 at = 0;
};

QHash<QString, CacheEntry>& cache()
{
    static QHash<QString, CacheEntry> s_cache;
    return s_cache;
}

struct Pending {
    QHash<QString, QString> result;
    int outstanding = 0;
    bool done = false;
    QPointer<QObject> context;
    std::function<void(const QHash<QString, QString>&)> callback;

    void complete()
    {
        if (done)
            return;
        done = true;
        if (context && callback)
            callback(result);
    }
};

/// A CDN's address names the CDN's edge, not the server: none
[[nodiscard]] QString countryOf(const QHostAddress& a)
{
    return isCdnAddress(a) ? QString() : countryCodeOf(a);
}

[[nodiscard]] QString codeFor(const QList<QHostAddress>& addresses)
{
    // First address with a known country wins; v4/v6 order is the resolver's
    for (const QHostAddress& a : addresses)
        if (QString cc = countryOf(a); !cc.isEmpty())
            return cc;
    return {};
}

[[nodiscard]] bool proxySet()
{
    const ProxySettings p = thePrefs.proxySettings();
    return p.useProxy && !p.host.isEmpty();
}

} // namespace

bool countryDnsAvailable()
{
    return !proxySet() || !thePrefs.proxyDohUrl().isEmpty();
}

void countryDnsLookup(const QString& name, QObject* context, std::function<void(QList<QHostAddress>)> done)
{
    // no address of its own; asking would show the resolver which I2P site is used
    if (GuardedNetworkAccessManager::isI2pHost(name)) {
        QTimer::singleShot(0, context, [done = std::move(done)] { done({}); });
        return;
    }
    const QString doh = activeDohUrl();
    if (!proxySet() || (!doh.isEmpty() && isLocalName(name))) {
        QHostInfo::lookupHost(name, context, [done = std::move(done)](const QHostInfo& info) {
            done(info.error() == QHostInfo::NoError ? info.addresses() : QList<QHostAddress>{});
        });
        return;
    }
    if (!doh.isEmpty()) {
        dohLookup(doh, name, context, std::move(done));
        return;
    }
    QTimer::singleShot(0, context, [done = std::move(done)] { done({}); });
}

void resolveHostCountries(const QStringList& hosts, QObject* context,
                          std::function<void(const QHash<QString, QString>&)> done)
{
    auto pending = std::make_shared<Pending>();
    pending->context = context;
    pending->callback = std::move(done);

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QStringList toResolve;
    for (const QString& raw : hosts) {
        const QString host = raw.trimmed();
        if (host.isEmpty() || pending->result.contains(host))
            continue;
        if (QHostAddress literal(host); !literal.isNull()) {
            pending->result.insert(host, countryOf(literal));
            continue;
        }
        if (GuardedNetworkAccessManager::isI2pHost(host)) {
            pending->result.insert(host, QString());
            continue;
        }
        if (const auto it = cache().constFind(host.toLower());
            it != cache().cend() && now - it->at < kCacheTtlSecs) {
            pending->result.insert(host, it->code);
            continue;
        }
        pending->result.insert(host, QString());
        toResolve.append(host);
    }

    if (!toResolve.isEmpty() && !countryDnsAvailable()) {
        for (const QString& host : std::as_const(toResolve))
            pending->result.insert(host, QString());
        toResolve.clear();
    }
    if (toResolve.isEmpty()) {
        pending->complete();
        return;
    }

    pending->outstanding = static_cast<int>(toResolve.size());
    for (const QString& host : std::as_const(toResolve)) {
        countryDnsLookup(host, context, [pending, host](const QList<QHostAddress>& addresses) {
            const QString cc = codeFor(addresses);
            // Only cache a real answer — a db that loads later should get another go
            if (!cc.isEmpty())
                cache().insert(host.toLower(), {cc, QDateTime::currentSecsSinceEpoch()});
            pending->result.insert(host, cc);
            if (--pending->outstanding == 0)
                pending->complete();
        });
    }
    // DoH takes a round trip through the proxy
    QTimer::singleShot(proxySet() ? kProxyTimeoutMs : kTimeoutMs, context, [pending] { pending->complete(); });
}

QString cachedHostCountry(const QString& rawHost)
{
    const QString host = rawHost.trimmed().toLower();
    if (host.isEmpty() || GuardedNetworkAccessManager::isI2pHost(host))
        return {};
    if (QHostAddress literal(host); !literal.isNull())
        return countryOf(literal);

    static QHash<QString, qint64> s_misses;   // host -> when a lookup came back empty
    static QSet<QString> s_inFlight;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (const auto it = cache().constFind(host); it != cache().cend() && now - it->at < kCacheTtlSecs)
        return it->code;
    auto* app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread())
        return {};
    if (const auto it = s_misses.constFind(host); it != s_misses.cend() && now - *it < kMissTtlSecs)
        return {};
    if (s_inFlight.contains(host) || !countryDnsAvailable())
        return {};
    s_inFlight.insert(host);
    countryDnsLookup(host, app, [host](const QList<QHostAddress>& addresses) {
        s_inFlight.remove(host);
        const QString cc = codeFor(addresses);
        const qint64 at = QDateTime::currentSecsSinceEpoch();
        if (cc.isEmpty()) {
            if (s_misses.size() > 4096)
                s_misses.clear();
            s_misses.insert(host, at);
        } else {
            s_misses.remove(host);
            cache().insert(host, {cc, at});
        }
    });
    return {};
}

} // namespace eMule
