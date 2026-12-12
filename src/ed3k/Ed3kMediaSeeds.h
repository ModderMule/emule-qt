#pragma once

/// @file Ed3kMediaSeeds.h
/// @brief Set versions a site node seeds (chaintube.md §5.2, ed3k-first.md phase 5): the site
/// daemon names each version it stores (`PUT /ed3k/v1/seed/<b3>`, Ed3kMediaServer); the node
/// follows it pinned, fetches the manifest and every member to disk (Ed3kMediaFiles, one at a
/// time, pinned: never evicted) and shares them. With ed3k.media.seedUrl (the daemon's public
/// media URL) each file is read from `<seedUrl>/ed3k/v1/set/<b3>/<path>` first and that URL is
/// handed out as its HTTP source (http-source.md §2.1); else from ed3k peers alone.
///
/// - Single files (`ed3k:file` attachments, in no set): `PUT /ed3k/v1/seed/<root>?sz=` without
///   key/id; read from `<seedUrl>/ed3k/v1/file/<root>` first, else over ed3k; pinned, shared.
/// - Kept in Config/ed3k/names/media-seeds.tsv: b3, key, id (base32), size of the manifest; a
///   single file: root, `-`, `-`, its size.
/// - A member that failed (no source, too large) is tried again after kRetryMs.

#include "Ed3kFfi.h"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <map>
#include <optional>
#include <set>

namespace eMule::ed3k {

class Ed3kNames;

class Ed3kMediaSeeds : public QObject {
    Q_OBJECT

public:
    /// Members that failed are tried again after this long.
    static constexpr int kRetryMs = 10 * 60 * 1000;
    static constexpr int kTickMs = 60 * 1000;

    Ed3kMediaSeeds(Ed3kNames& names, const QString& file, QObject* parent = nullptr);

    /// The HTTP base files are read from first (ed3k.media.seedUrl); empty: ed3k only.
    void setBaseUrl(const QString& url);
    /// Seeds version @p b3 (manifest of @p sz bytes) of set (@p key, @p id); kept across restarts.
    void add(const ::ed3k::Key32& key, const QByteArray& id, const ::ed3k::Root& b3, std::uint64_t sz);
    /// Seeds single file @p root of @p sz bytes (no set); kept across restarts.
    void addFile(const ::ed3k::Root& root, std::uint64_t sz);
    /// Stops seeding @p b3 (its files may be evicted then). false: not seeded.
    bool remove(const ::ed3k::Root& b3);
    [[nodiscard]] bool has(const ::ed3k::Root& b3) const { return m_seeds.contains(b3); }
    [[nodiscard]] int count() const { return int(m_seeds.size()); }
    /// Manifests (b3) of the set seeds (the media cache keeps them).
    [[nodiscard]] std::set<::ed3k::Root> manifests() const;
    /// Whether every file of @p b3 is held on disk (tests, logs).
    [[nodiscard]] bool complete(const ::ed3k::Root& b3);
    /// Tick and retry times (tests).
    void setTimes(int tickMs, int retryMs);
    /// Seeding runs only while on (the media server listens, ed3k.media.seed).
    void setActive(bool on);
    [[nodiscard]] bool active() const { return m_active; }
    /// Looks at what is missing now (after a start, a new seed, a file in).
    void pump();

private:
    struct Seed {
        ::ed3k::Key32 key{};
        QByteArray id;   ///< empty: a single file, no set
        std::uint64_t sz = 0;
        [[nodiscard]] bool single() const { return id.isEmpty(); }
    };
    struct File {
        ::ed3k::Root root;
        std::uint64_t size = 0;
        QString url;      ///< read from here first; empty: ed3k only
        QString hashes;   ///< its hash body there; empty: none (one block)
    };

    void load();
    void save() const;
    /// The files of a seed: its manifest and the members it lists; empty while the manifest
    /// is not here.
    [[nodiscard]] std::vector<File> filesOf(const ::ed3k::Root& b3, const Seed& s);
    /// The same as last parsed (a manifest never changes: it is named by its root).
    [[nodiscard]] const std::vector<File>& knownFilesOf(const ::ed3k::Root& b3, const Seed& s);
    void onFileDone(const QByteArray& root, bool ok);

    Ed3kNames& m_names;
    QString m_file;
    QString m_base;
    std::map<::ed3k::Root, Seed> m_seeds;
    /// files of the seeds whose manifest is here; gone with the seed or a new base URL
    std::map<::ed3k::Root, std::vector<File>> m_files;
    std::vector<File> m_unknown;   ///< knownFilesOf() of a seed without manifest
    /// the file fetched now
    std::optional<::ed3k::Root> m_current;
    /// failed files: tried again after m_retryMs (ms since the epoch)
    std::map<::ed3k::Root, qint64> m_failed;
    int m_retryMs = kRetryMs;
    bool m_active = false;
    QTimer m_tick;
};

} // namespace eMule::ed3k
