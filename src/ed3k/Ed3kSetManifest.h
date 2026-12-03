#pragma once

/// @file Ed3kSetManifest.h
/// @brief A set manifest read for showing and choosing members (file-set.md §1, §2.3): title,
/// id, seq and the members with their paths. Pure, no engine: the core checked the manifest
/// already (SetManifest, SetInner); this only reads it, it checks nothing beyond the framing.
///
/// Also the local names of member paths (§2.2: names a file system cannot hold are changed
/// by the reader) and a path kept below the set's directory.

#include "Ed3kFfi.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>
#include <vector>

namespace eMule::ed3k {

struct Ed3kSetEntry {
    ::ed3k::Root root;
    std::uint64_t size = 0;
    /// "dir/sub/name", "/" between components
    QString path;
    QByteArray ed2k;          ///< 16 B or empty
    bool isSet = false;       ///< an inner set's manifest (§2.5)
    bool mount = false;       ///< a directory another set fills (multi-author-set.md §2)
    std::uint32_t setFiles = 0;
    std::uint64_t setSize = 0;
    /// a sealed member: root and size are the sealed file's (nonce ‖ cipher, 12 bytes more):
    /// with the epoch key of a paid set (subscription.md §8.1 `epoch`), or k_data of a hidden
    /// set's link (hidden-set.md §4.2 `sealed`)
    std::optional<std::uint64_t> epoch;
    bool sealed = false;
    /// Member.links (hoster.md §5): links that deliver this member whole, at most 4
    QStringList links;
    [[nodiscard]] bool isSealed() const { return epoch.has_value() || sealed; }
};

/// FileSet.torrent (torrent.md §1): the set is a torrent's
struct Ed3kSetTorrent {
    QByteArray btih;          ///< 20 B or empty
    QByteArray btmh;          ///< 32 B or empty
    QByteArray info;          ///< 32 B root of the info dictionary or empty
    std::uint32_t infoSize = 0;
};

/// FileSet.usenet (usenet.md §3): the set is a Usenet post's
struct Ed3kSetUsenet {
    QByteArray id;            ///< 32 B post id
    ::ed3k::Root list;        ///< root of the article list
    std::uint32_t listSize = 0;
};

/// One file of an article list (usenet.md §2).
struct Ed3kArticlePost {
    QString name;
    std::uint64_t size = 0;
    QStringList ids;          ///< message IDs of parts 1 to n, no "<>"
};

struct Ed3kSetManifest {
    QString title;
    QByteArray id;
    std::uint64_t seq = 0;
    QByteArray key;           ///< the author's key (32 B) or empty
    QStringList dirs;
    std::vector<Ed3kSetEntry> files;
    QByteArray offer;         ///< FileSet.offer (subscription.md §3): a serialised SignedOffer; empty = not paid
    QStringList exts;         ///< FileSet.exts (§5.3): the author's suggested file types, lower case, no dot
    std::optional<Ed3kSetTorrent> torrent;
    std::optional<Ed3kSetUsenet> usenet;

    /// "ed3kset" ‖ 0x01 ‖ SetFile; nullopt: not one.
    [[nodiscard]] static std::optional<Ed3kSetManifest> parse(const QByteArray& file);
};

/// "ed3knzb" ‖ 0x01 ‖ ArticleList (usenet.md §2), its files in order; nullopt: not one.
[[nodiscard]] std::optional<std::vector<Ed3kArticlePost>> parseEd3kArticleList(const QByteArray& file);

/// @p path below @p dir with names every file system holds (§2.2); empty: it would leave
/// @p dir (never for a path the core accepted).
[[nodiscard]] QString ed3kSetLocalPath(const QString& dir, const QString& path);
/// One path component made safe (reserved names, `:`, trailing dot or space, control chars).
[[nodiscard]] QString ed3kSafeName(const QString& name);

} // namespace eMule::ed3k
