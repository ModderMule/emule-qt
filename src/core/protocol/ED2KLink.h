#pragma once

/// @file ED2KLink.h
/// @brief ED2K link parsing — modern C++23 replacement for MFC CED2KLink hierarchy.
///
/// Replaces the CED2KLink / CED2KFileLink / CED2KServerLink class hierarchy
/// with value-type structs and a std::variant-based ED2KLink type.
/// Parsing returns std::optional instead of throwing exceptions.

#include "net/Address.h"
#include "utils/SafeFile.h"
#include "utils/Types.h"
#include "crypto/AICHData.h"

#include <QString>
#include <QUrlQuery>

#include <array>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace eMule {

enum class ED2KLinkType { File, Server, ServerList, NodesList, Search, HttpCache };

/// Upper bound on the sources one link may carry. Link text is untrusted input, and
/// each entry can cost a DNS lookup plus a dial attempt.
inline constexpr int kMaxLinkSources = 64;

struct ED2KServerLink {
    QString address;    ///< IPv4/IPv6 literal (never bracketed) or a hostname
    uint16 port = 0;
    /// Dual-stack server's IPv6 literal (never bracketed), from the `v6=` field after
    /// the closing "/" (ipv6-spec §6.4). Empty when absent; always empty when
    /// @a address is itself an IPv6 literal. Reached on the same @a port.
    QString address6;
    [[nodiscard]] QString toLink() const;
};

/// One source hint carried by a file link.
struct ED2KLinkSource {
    QString hostname;   ///< As written, brackets stripped: DNS name or IP literal
    uint16  port = 0;
    Address address;    ///< Non-null when @a hostname is a literal — no DNS needed
    QString url;        ///< Non-empty when this came from `s=<url>` (an HTTP source)
};

/// Which optional parts ED2KFileLink::toLink() emits. All false reproduces the
/// canonical `ed2k://|file|NAME|SIZE|HASH|/` form.
struct ED2KLinkFormat {
    bool partHashes = false;   ///< `p=hash:hash:…`
    bool aichHash   = false;   ///< `h=<base32>`
    bool sources    = false;   ///< `s6=[v6]:port` and/or `sources,host:port`
    bool html       = false;   ///< wrap in `<a href="…">name</a>`
};

struct ED2KFileLink {
    /// Kept as a member type so existing call sites keep compiling.
    using HostnameSource = ED2KLinkSource;

    QString name;
    uint64 size = 0;
    std::array<uint8, 16> hash{};
    AICHHash aichHash;
    bool hasValidAICHHash = false;
    std::unique_ptr<SafeMemFile> hashset;
    std::vector<std::array<uint8, 16>> partHashes;   ///< Parsed `p=`, for re-emission
    std::vector<ED2KLinkSource> hostnameSources;
    [[nodiscard]] QString toLink(const ED2KLinkFormat& fmt = {}) const;
};

struct ED2KServerListLink {
    QString address;
    [[nodiscard]] QString toLink() const;
};

struct ED2KNodesListLink {
    QString address;
    [[nodiscard]] QString toLink() const;
};

struct ED2KSearchLink {
    QString searchTerm;
    [[nodiscard]] QString toLink() const;
};

/// Longest config link we will look at, in octets. The format's own bound —
/// anything larger is not a link somebody typed, it is something being pushed.
inline constexpr int kMaxHttpCacheLinkBytes = 4096;

/// An HTTP Cache upload-configuration link:
/// `ed2k://|httpcache|NAME|BASEURL|SECRET|k=ID|/`
///
/// @a secret is an upload credential. It must never be logged, never echoed back
/// into a message a user did not ask for, and never sent anywhere except the
/// server named by @a baseUrl — and then only after that server has proved it is
/// a cache. See docs/protocol/http-cache-spec.md §8.1.
struct ED2KHttpCacheLink {
    QString name;      ///< Display label, may be empty. Never an identifier.
    QString baseUrl;   ///< Absolute http/https; no query, fragment or user:pass@
    QString secret;    ///< The API key. Opaque — never parse it.
    QString keyId;     ///< Optional `k=`, display only. `[A-Za-z0-9._-]{1,32}`

    /// Rebuild the link. Percent-encodes every field, so a name carrying `|` or
    /// non-ASCII round-trips through parseED2KLink().
    [[nodiscard]] QString toLink() const;
};

using ED2KLink = std::variant<ED2KFileLink, ED2KServerLink,
                               ED2KServerListLink, ED2KNodesListLink,
                               ED2KSearchLink, ED2KHttpCacheLink>;

/// Parse an ed2k:// or magnet: URI. Returns std::nullopt on failure.
/// Accepts the percent-encoded spelling too, see normalizeEd2kLink().
[[nodiscard]] std::optional<ED2KLink> parseED2KLink(const QString& uri);

/// `ed2k://%7Cfile%7C…%7C/` → `ed2k://|file|…|/`. Browsers dispatch this spelling
/// (an encoded '|' parses as a URL, a raw one does not); MFC ProcessED2KLink decodes it too.
/// Any other text is returned unchanged.
[[nodiscard]] QString normalizeEd2kLink(const QString& text);

/// The source hints this client advertises in its own links: the configured
/// eD2K hostname (a DNS name or an IPv6 literal) plus our public IPv6 when the
/// advertise gate allows it. Empty when nothing is publishable.
[[nodiscard]] std::vector<ED2KLinkSource> ownLinkSourceHints();

/// Our own public IPv4 as a link source: MFC's GetED2kLink(bSource) variant, used by
/// the web interface. Nothing while firewalled or without a known address.
[[nodiscard]] std::optional<ED2KLinkSource> ownIPv4LinkSource(uint32 publicIpNetOrder,
                                                              bool firewalled, uint16 port);
[[nodiscard]] std::vector<ED2KLinkSource> ownIpLinkSourceHints();

/// Determine the type of an ED2KLink variant.
[[nodiscard]] ED2KLinkType linkType(const ED2KLink& link);

/// @p uri with an HTTP Cache secret replaced by an ellipsis, for a log line, an
/// error message or anything else a user might paste onward. An `ed3k:` link has the
/// values of its credentials replaced the same way: `s`, `p`, `k`, and `key` of an
/// `ed3k:cache` link (batch 15; other `key`s are public). Any other link — and
/// anything unparseable — comes back unchanged, so this is safe to wrap around
/// every place that reports link text back.
///
/// Deliberately works on the raw `|` split rather than on a parsed link: the only
/// links that reach an error path are the malformed ones.
[[nodiscard]] QString redactLinkSecret(const QString& uri);

/// The parameters of an `ed3k:` link, still percent-encoded. One without `=` is left out
/// (ed3k Protocol.md §13.2), as in the engine's reader. Empty: no `?`.
[[nodiscard]] QUrlQuery ed3kLinkQuery(const QString& link);

/// Plain `ed2k://|file|name|size|hash|/` from a hex hash, name stripped + percent-encoded
/// like ED2KFileLink::toLink (MFC CreateED2kLink), so '|' or '%' can't corrupt it.
[[nodiscard]] QString ed2kFileLink(const QString& name, uint64 size, const QString& hexHash);

} // namespace eMule
