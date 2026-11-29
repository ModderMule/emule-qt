#pragma once

/// @file HosterWebBackend.h
/// @brief What the web page may ask of the hoster downloads.
///
/// Core never links the ed3k module, so the Hoster page talks to this interface
/// and DaemonApp installs the implementation — the TorrentWebBackend seam. Rows are
/// GetHosterItems maps; the /api/v1/hoster routes use it too.

#include <QCborArray>
#include <QCborMap>
#include <QString>

#include <functional>
#include <optional>

namespace eMule {

class HosterWebBackend {
public:
    virtual ~HosterWebBackend() = default;

    /// False without a hoster join, or while ed3k is off.
    [[nodiscard]] virtual bool available() const = 0;
    /// The GetHosterItems rows.
    [[nodiscard]] virtual QCborArray items() const = 0;
    /// Links one per line; @p package non-empty: they form a new package. Returns the count added.
    virtual int addLinks(const QString& text, const QString& package) = 0;
    /// "pause", "resume", "retry", "remove" or "delete" (HosterAction).
    virtual bool action(quint32 id, const QString& op) = 0;
    /// A link container (DLC, RSDF, CCF): all its links added. @p done runs once, mostly later,
    /// with the count added, else 0 and why.
    virtual void openContainer(const QByteArray& data, const QString& fileName,
                               std::function<void(int added, const QString& error)> done) = 0;

    // -- hoster proxy (proxy.md) --------------------------------------------

    /// Proxy download from now on, or no longer (HosterAction "proxy" / "proxyStop").
    /// Empty: taken; else why not (English).
    virtual QString setViaProxy(quint32 id, bool on) = 0;
    /// GetHosterProxyBuy; nullopt: no such item, or no proxy download.
    [[nodiscard]] virtual std::optional<QCborMap> proxyBuy(quint32 id) const = 0;
    /// GetProxyCache; empty without ed3k.
    [[nodiscard]] virtual QCborMap proxyCache() const = 0;
    enum class CacheAction : int { Remove = 1, SeedOn = 2, SeedOff = 3, Export = 4 };
    /// ProxyCacheAction. Empty: done (an export runs on); else why not.
    virtual QString proxyCacheAction(CacheAction action, const QString& link, qint64 size, const QString& folder) = 0;
};

} // namespace eMule
