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
#include <QStringList>

#include <expected>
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
    /// Links one per line; @p package non-empty: they form a new package; @p category 0: none.
    /// Returns the count added.
    virtual int addLinks(const QString& text, const QString& package, int category) = 0;
    /// HosterAction "category". Returns the count done.
    virtual int setCategory(const QList<quint32>& ids, int category) = 0;
    /// "pause", "resume", "retry", "remove" or "delete" (HosterAction).
    virtual bool action(quint32 id, const QString& op) = 0;
    /// action() on many ids at once (a package): one save, one queue pass. Returns the count done.
    virtual int actionMany(const QList<quint32>& ids, const QString& op)
    {
        int done = 0;
        for (const quint32 id : ids)
            done += action(id, op) ? 1 : 0;
        return done;
    }
    /// JD's Priority (-3..3) of @p packageIds and of the items @p ids (HosterAction "packagePriority" /
    /// "priority"). Returns the count done.
    virtual int setPriority(const QList<quint32>& packageIds, const QList<quint32>& ids, int priority)
    {
        Q_UNUSED(packageIds) Q_UNUSED(ids) Q_UNUSED(priority)
        return 0;
    }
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

    // -- hoster uploads (docs/hoster-upload.local.md §6.8); builds without them answer nullopt / an error

    /// GetHosterUploads; nullopt: not available.
    [[nodiscard]] virtual std::optional<QCborMap> uploads() const { return std::nullopt; }
    /// GetHosterUploadHosts; nullopt: not available.
    [[nodiscard]] virtual std::optional<QCborMap> uploadHosts() const { return std::nullopt; }
    /// StartHosterUpload: shared files by eD2K hash (hex); @p mode -1 the prefs'. The job ids, or why not.
    virtual std::expected<QStringList, QString> startUpload(const QStringList& md4s, const QStringList& hosts, int mode)
    {
        Q_UNUSED(md4s) Q_UNUSED(hosts) Q_UNUSED(mode)
        return std::unexpected(QStringLiteral("no hoster uploads"));
    }
    /// HosterUploadAction. Empty: done; else why not.
    virtual QString uploadAction(const QString& id, const QString& op)
    {
        Q_UNUSED(id) Q_UNUSED(op)
        return QStringLiteral("no hoster uploads");
    }
    /// SetHosterUploadKeep. Empty: done.
    virtual QString uploadKeep(const QStringList& md4s, bool keep)
    {
        Q_UNUSED(md4s) Q_UNUSED(keep)
        return QStringLiteral("no hoster uploads");
    }
};

} // namespace eMule
