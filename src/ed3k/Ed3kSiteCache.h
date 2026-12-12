#pragma once

/// @file Ed3kSiteCache.h
/// @brief Website manifests and members kept on disk across restarts (name.md §6.4), for
/// Ed3kNames: one file each under Config/ed3k/site-cache/, up to a total (2 GiB by
/// default); the ones used longest ago go first (LRU by file modification time, touched on
/// each use), but never those of a set the user follows (setKeep, §6.4). Not secrets: what a
/// visitor of the site fetched anyway.
///
/// - `s-<site key>`: the newest manifest held of a set (siteKey of Ed3kNames).
/// - `m-<root hex>`: a member's bytes. Checked against its root when read back; a file that
///   is not (a broken disk, an edit) is removed, so only verified bytes are sent (§6.3).

#include "Ed3kFfi.h"

#include <QByteArray>
#include <QSet>
#include <QString>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>

namespace eMule::ed3k {

class Ed3kSiteCache {
public:
    static constexpr std::uint64_t kDefaultMax = 2ULL * 1024 * 1024 * 1024;
    /// Never evicted (§6.4: a set the user chose to follow goes only when the user removes it).
    struct Keep {
        QSet<QString> sites;               ///< site keys (their manifests)
        std::set<::ed3k::Root> members;
    };
    using KeepFn = std::function<Keep()>;

    explicit Ed3kSiteCache(QString dir, std::uint64_t max = kDefaultMax);

    /// The total kept at most (tests make it small); shrinks at once.
    void setMax(std::uint64_t max);
    [[nodiscard]] std::uint64_t max() const { return m_max; }
    /// What evict() spares, asked when it runs; null: nothing.
    void setKeep(KeepFn keep) { m_keep = std::move(keep); }
    /// What the files take now.
    [[nodiscard]] std::uint64_t bytes() const { return m_bytes; }
    [[nodiscard]] const QString& dir() const { return m_dir; }

    /// Keeps @p manifest as the one of @p site (written over an older one).
    void putManifest(const QString& site, const QByteArray& manifest);
    /// The manifest kept of @p site, touched; nullopt: none.
    [[nodiscard]] std::optional<QByteArray> manifest(const QString& site);
    /// Keeps a verified member (nothing when kept already: touched then).
    void putMember(const ::ed3k::Root& root, const QByteArray& data);
    /// The bytes of a member kept, checked against @p root and touched; nullopt: none or broken.
    [[nodiscard]] std::optional<QByteArray> member(const ::ed3k::Root& root);
    [[nodiscard]] bool hasMember(const ::ed3k::Root& root) const;
    /// The size of a member kept; 0: none.
    [[nodiscard]] std::uint64_t memberSize(const ::ed3k::Root& root) const;
    /// member() split for a worker: where it is (empty: none, or not written yet), then the
    /// read and the check under its root (any thread), then dropMember() of a bad one.
    [[nodiscard]] QString memberPath(const ::ed3k::Root& root);
    [[nodiscard]] static std::optional<QByteArray> readVerified(const QString& path, const ::ed3k::Root& root);
    void dropMember(const ::ed3k::Root& root);
    /// Whether a manifest of @p site is kept (not touched).
    [[nodiscard]] bool hasManifest(const QString& site) const;

private:
    /// A file kept, as scan() or put() saw it: no stat of the folder at each use.
    struct Kept {
        std::uint64_t size = 0;
        qint64 usedMs = 0;      ///< last use (LRU)
        qint64 touchedMs = 0;   ///< its modification time on disk
    };

    void scan();
    /// Used now; the file time follows on a worker, at most once a minute.
    void use(const QString& name, Kept& kept);
    void put(const QString& name, const QByteArray& data);
    std::optional<QByteArray> read(const QString& name);
    void remove(const QString& name);
    /// The oldest go until the total is at most m_max; @p keep stays.
    void evict(const QString& keep = {});
    [[nodiscard]] QString path(const QString& name) const;
    [[nodiscard]] static QString memberName(const ::ed3k::Root& root);
    [[nodiscard]] static QString manifestName(const QString& site);

    QString m_dir;
    std::uint64_t m_max = kDefaultMax;
    std::uint64_t m_bytes = 0;
    std::map<QString, Kept> m_kept;
    KeepFn m_keep;
};

} // namespace eMule::ed3k
