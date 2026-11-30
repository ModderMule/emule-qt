#pragma once

/// @file Ed3kProxyPlan.h
/// @brief Buying a hoster file through proxies (proxy.md §6-§8): which piece is asked of which
/// proxy, the commitments kept, cross-check samples between proxies of different sites, disputes.
/// Pure (no engine, no clock); Ed3kProxyBuyer drives it. Saved with the download.
/// Mirrors (§7.1): several links of one file. Commitments, `have` and CHANGED stay per link, so a
/// proxy is known per link it fetches (From); link 0 is the download's own.
///
/// - a piece is 4 MiB; its bytes on disk have one owner, the proxy they came from
/// - a proxy is only ever told the pieces got from itself (§7), see Proxy::pieces
/// - samples come from the user's own premium account first (Own, the third source of §7), else
///   from a proxy of another site
/// - a dropped proxy loses its pieces (fetched again elsewhere); its commitments stay as evidence

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>

#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace eMule::ed3k {

class Ed3kProxyPlan {
public:
    using Key = std::array<std::uint8_t, 32>;
    using Node = std::array<std::uint8_t, 16>;
    static constexpr std::uint64_t kPiece = 4ULL << 20;
    static constexpr std::uint64_t kBlock = 256ULL << 10;
    static constexpr std::uint32_t kSampleEvery = 64;   ///< §7: 1 sample per 64 pieces, at least 1
    static constexpr std::uint32_t kAliasSites = 3;     ///< §6.3, §7.1: publisher sites of an ALIAS record
    static constexpr std::int64_t kOwnDecidesS = 24 * 3600;    ///< §6.3: an own fetch that soon after the piece
    static constexpr std::int64_t kChecksApartS = 24 * 3600;   ///< §7.1: own Checks of two links

    /// A proxy and the link it fetches.
    struct From {
        Node node{};
        std::uint32_t link = 0;
        From() = default;
        From(const Node& n, std::uint32_t l = 0) : node(n), link(l) {}   // NOLINT: a node alone fetches link 0
        auto operator<=>(const From&) const = default;
    };
    enum class LinkState : int {
        Active = 0,
        Left,   ///< replaced at its hoster, its pieces shown to be the file's: kept, nothing more bought
        Out,    ///< not the same file: nothing of it counts
    };
    /// What shows that two links are one file (§7.1), strongest first.
    enum class Shown : int { No = 0, Kad, Checksum, Root };
    struct Link {
        Key id{};
        LinkState state = LinkState::Active;
        QString why;                  ///< of Left, Out
        std::uint64_t size = 0;       ///< of the own Check; 0: not told
        QString checkType;            ///< own Checks ("md5", ...): the value seen from..to (unix s)
        QString checkValue;
        std::int64_t checkFrom = 0;
        std::int64_t checkTo = 0;
        std::optional<Key> kadRoot;   ///< its ALIAS SAME record, by kadSites publisher sites
        std::uint32_t kadSites = 0;
    };

    /// A verified commitment (§6.2). blocks: only until the piece is here (saved no longer).
    struct Commit {
        std::uint32_t index = 0;
        std::uint32_t day = 0;
        Key cv{};
        std::vector<Key> blocks;
        QByteArray sig;
        std::int64_t at = 0;   ///< unix s it came; 0: not known
    };
    /// A piece fetched by this node itself, with the user's own account.
    struct Own {
        Key cv{};
        std::uint32_t day = 0;   ///< Unix time / 86,400 of the fetch
        bool proves = false;     ///< from the link itself, or a mirror its checksum shows to be the same file
        bool link = false;       ///< from a link of the download
        std::uint32_t at = 0;    ///< that link; else the link it proves
        std::int64_t time = 0;   ///< unix s of the fetch; 0: not known
    };
    struct Proxy {
        Node node{};
        std::uint32_t link = 0;
        QString ep4;   ///< "ip:port"; empty: none
        QString ep6;
        QString site;  ///< siteKey() of its address; empty: unknown (never counts as another site)
        std::uint64_t floor = 0;      ///< µ per MiB, from its ad
        bool resumable = true;
        QString checksum;             ///< ProxyState.checksum, a claim
        std::optional<Key> root;      ///< ProxyState.root, a hint
        std::int64_t resumeAt = 0;    ///< unix s: not asked before
        std::uint64_t paid = 0;       ///< µ
        bool dropped = false;
        QString dropReason;
        std::set<std::uint32_t> pieces;             ///< received and checked against its commitment
        std::map<std::uint32_t, Commit> commits;
    };

    Ed3kProxyPlan() = default;

    /// Larger files (as packmule's PROXY_SIZE_MAX) are not taken: the size is a proxy's claim, and
    /// the plan keeps and walks its pieces.
    static constexpr std::uint64_t kMaxSize = 1ULL << 40;

    /// 0 = not known yet; set once (another size is another file). Above kMaxSize: not taken.
    void setSize(std::uint64_t size) { m_size = size <= kMaxSize ? size : 0; }
    [[nodiscard]] std::uint64_t size() const { return m_size; }
    [[nodiscard]] std::uint32_t pieceCount() const { return std::uint32_t((m_size + kPiece - 1) / kPiece); }
    [[nodiscard]] std::uint64_t pieceLen(std::uint32_t index) const;

    /// The proxy @p from, made when missing.
    Proxy& proxy(const From& from);
    [[nodiscard]] const Proxy* find(const From& from) const;
    [[nodiscard]] const std::map<From, Proxy>& proxies() const { return m_proxies; }
    /// The node was found lying (on any link).
    [[nodiscard]] bool droppedNode(const Node& node) const;
    /// Not dropped, and pieces came from it or it is connected now.
    [[nodiscard]] int usable() const;

    /// What a commitment (or a Check, a split) did.
    struct Outcome {
        std::vector<Node> dropped;             ///< proxies found lying
        std::vector<std::uint32_t> lost;       ///< pieces to be fetched again (their owner dropped)
        std::vector<std::uint32_t> left;       ///< links used no more
    };

    /// The pieces the join has from elsewhere (peers of a known root): never asked.
    using HaveElsewhere = std::function<bool(std::uint32_t)>;
    void setElsewhere(HaveElsewhere f) { m_elsewhere = std::move(f); }

    // -- mirrors (§7.1) ------------------------------------------------------
    /// The number of link @p id, added when missing. The first is the download's own.
    std::uint32_t addLink(const Key& id);
    [[nodiscard]] const std::vector<Link>& links() const { return m_links; }
    [[nodiscard]] std::optional<std::uint32_t> linkOf(const Key& id) const;
    /// An own Check of @p link. A checksum that differs from another link's: not mirrors.
    Outcome setCheck(std::uint32_t link, std::uint64_t size, const QString& type, const QString& value, std::int64_t at);
    void setKad(std::uint32_t link, const Key& root, std::uint32_t sites);
    /// Links share a root whose whole file the pieces are not: Kad pairs none of this file any more.
    void setKadDead() { m_kadDead = true; }
    [[nodiscard]] Shown shown(std::uint32_t a, std::uint32_t b) const;
    /// Own Checks told one strong checksum for both, at most kChecksApartS apart.
    [[nodiscard]] bool sameChecksum(std::uint32_t a, std::uint32_t b) const;
    /// Pieces of @p link may be bought: the download's own, or shown to be one file with what is here.
    [[nodiscard]] bool usable(std::uint32_t link) const;
    /// A piece of it was compared with another link's, or verified; the link most pieces are of needs none.
    [[nodiscard]] bool compared(std::uint32_t link) const;
    /// The link most pieces are of; nullopt: nothing here and nothing asked.
    [[nodiscard]] std::optional<std::uint32_t> base() const;
    /// Pieces of two links are here that only Kad records pair: their root.
    [[nodiscard]] std::optional<Key> kadOnly() const;
    /// Sample first: plans one piece of every link not compared yet at one of its proxies.
    void planMirrors(const std::function<std::uint32_t(std::uint32_t)>& random, const std::set<From>& connected);
    /// Pieces two links disagree on, each in itself not: a third source per link decides.
    [[nodiscard]] std::set<std::uint32_t> linkConflicts() const;
    /// A proxy of a link in conflict at @p index that could tell more.
    [[nodiscard]] bool thirdSource(std::uint32_t index, const std::set<From>& connected) const;
    /// Not mirrors: goes on with one link, the others' pieces are lost; nobody is blamed.
    Outcome splitAt(std::uint32_t index);
    /// The whole file is wrong: not mirrors if every link's own pieces stand; empty: they don't.
    Outcome splitWhole();
    /// CHANGED on @p link: it leaves; @p keep: its pieces stay.
    Outcome leave(std::uint32_t link, bool keep, const QString& why);
    /// Pieces of more than one link are here.
    [[nodiscard]] bool mixed() const;

    /// The piece to ask @p node for next, marked in flight there; nullopt: nothing for it.
    /// @p focus: a player reads there, missing pieces from it on first. A not resumable proxy
    /// gets a piece only alone, in order from 0 (§5, §8).
    std::optional<std::uint32_t> next(const From& from, std::uint32_t focus = 0);
    /// The asks of @p node are void (stream gone, ranges void): pieces free again.
    void release(const From& from);
    [[nodiscard]] bool inFlight(std::uint32_t index) const;
    /// Right after next(): @p node fetches @p index for its bytes (not as a sample, not beside another).
    [[nodiscard]] bool wantsBytes(const From& from, std::uint32_t index) const;

    /// A verified commitment of @p node. Another cv than its own earlier one drops it; another
    /// cv than another proxy's opens a dispute, which a third one decides.
    Outcome commit(const From& from, const Commit& c);
    /// @p node's piece is here, checked against its commitment; @p written: its bytes are on disk.
    void got(const From& from, std::uint32_t index, bool written);
    /// Drops @p node: its pieces are lost.
    Outcome drop(const Node& node, const QString& reason);

    /// §7: plans samples of each resumable proxy's pieces at a proxy of another site.
    /// @p random(n): 0..n-1. Samples at a checker that went away are planned again.
    /// @p own: this node can fetch pieces itself now: they are samples of ownNext() instead, pieces
    /// committed @p today or the day before first (only these prove a lie, §6.3).
    void planSamples(const std::function<std::uint32_t(std::uint32_t)>& random, const std::set<From>& connected,
                     bool own = false, std::uint32_t today = 0);
    /// The piece to fetch with the own account: a dispute, else a planned sample.
    [[nodiscard]] std::optional<std::uint32_t> ownNext() const;
    /// The own account's piece. Proxies that committed another value on @p o.day or the day before
    /// lied (a later fetch is inconclusive: the hoster may have replaced the file); decides a dispute.
    Outcome own(std::uint32_t index, const Own& o);
    [[nodiscard]] const std::map<std::uint32_t, Own>& owns() const { return m_own; }
    /// No own samples any more: they are planned at proxies again.
    void clearOwnPlanned() { m_ownPlanned.clear(); }
    [[nodiscard]] const std::set<std::uint32_t>& ownPlanned() const { return m_ownPlanned; }
    /// @p node's pieces were compared with the own account's and agreed at least once.
    [[nodiscard]] bool ownSampled(const From& from) const;
    /// Own fetches that differ from a commitment too old to count against its proxy.
    [[nodiscard]] int ownInconclusive() const;
    /// Verified piece values against the own fetches: true they agree, false they differ, nullopt: none tells.
    [[nodiscard]] std::optional<bool> ownAgrees(const std::vector<Key>& cvs, std::uint32_t link = 0) const;
    /// §6.3: a piece fetched from a link of the download itself fits them, one a proxy committed.
    [[nodiscard]] bool ownFits(const std::vector<Key>& cvs) const;
    /// The planned ones are not asked any more (a root verifies the pieces).
    void clearSamples()
    {
        m_samples.clear();
        m_ownPlanned.clear();
    }
    [[nodiscard]] const std::set<std::pair<From, std::uint32_t>>& samples() const { return m_samples; }
    /// @p node's pieces were compared with another site's and agreed at least once.
    [[nodiscard]] bool sampled(const From& from) const;
    [[nodiscard]] const std::set<std::uint32_t>& disputes() const { return m_disputes; }

    /// Every piece is here (or elsewhere).
    [[nodiscard]] bool whole() const;
    [[nodiscard]] std::uint64_t bytesHere() const;
    [[nodiscard]] std::optional<Node> owner(std::uint32_t index) const;
    [[nodiscard]] std::optional<From> ownerFrom(std::uint32_t index) const;
    /// The piece values in order, of the bytes on disk; nullopt: not whole from proxies.
    [[nodiscard]] std::optional<std::vector<Key>> cvs() const;
    /// Verified piece values (an independent root's): pieces owned with another value are lost
    /// and their proxies dropped.
    Outcome applyVerified(const std::vector<Key>& cvs);
    /// Bytes got from @p node over all links (its late receipt).
    [[nodiscard]] std::uint64_t bytesFrom(const Node& node) const;
    /// The same of one link.
    [[nodiscard]] std::uint64_t bytesOf(const From& from) const;
    /// Checksums of two proxies at different sites agree: confidence, never an independent root.
    [[nodiscard]] QString agreedChecksum() const;
    /// FileRequest.have for @p node: pieces got from it alone, LSB first (§7).
    [[nodiscard]] std::vector<std::uint8_t> haveBits(const From& from) const;
    /// §8 CHANGED: everything is another file's.
    void reset();

    [[nodiscard]] QJsonObject toJson() const;
    static Ed3kProxyPlan fromJson(const QJsonObject& o);

    /// ip-diversity.md §1 site: /24 or /48 of "ip:port" text; empty when it does not parse.
    [[nodiscard]] static QString siteKey(const QString& endpoint);
    [[nodiscard]] static QString hex(const Node& n);
    [[nodiscard]] static std::optional<Node> nodeFromHex(const QString& s);

    /// An ad found (§9), as the ranking needs it.
    struct Offer {
        Node node{};
        std::uint64_t floor = 0;
        std::uint64_t maxSize = 0;   ///< 0 = no limit
        std::uint64_t quota = 0;
        bool resumable = true;
        int history = 0;             ///< pieces bought there before
        std::uint32_t link = 0;
    };
    /// A hash that proves a file: not a CRC (§6.3).
    [[nodiscard]] static bool strongHash(const QString& type, const QString& value);
    /// Best first: within @p maxPrice and size, resumable, quota for the file, own history, floor.
    [[nodiscard]] static std::vector<Offer> rank(std::vector<Offer> offers, std::uint64_t maxPrice, std::uint64_t size);

private:
    void settle(std::uint32_t index, Outcome& out);
    void dropInto(const Node& node, const QString& reason, Outcome& out);
    [[nodiscard]] bool otherSite(const Proxy& a, const Proxy& b) const;
    /// @p o shows that @p c is not the hoster's piece.
    [[nodiscard]] bool refutes(const Own& o, std::uint32_t link, const Commit& c) const;
    /// @p o tells about the file of @p link.
    [[nodiscard]] bool proves(const Own& o, std::uint32_t link) const;
    [[nodiscard]] bool otherChecksum(std::uint32_t a, std::uint32_t b) const;
    /// The bytes of @p p count: not dropped, its link is the file's.
    [[nodiscard]] bool live(const Proxy& p) const;
    [[nodiscard]] bool out(std::uint32_t link) const;
    [[nodiscard]] bool verified(std::uint32_t link) const;
    [[nodiscard]] std::size_t owned(std::uint32_t link) const;
    /// §7.1: a root is proven, so one piece of a link nothing shows yet tells.
    [[nodiscard]] bool trial(std::uint32_t link) const;
    void leaveInto(std::uint32_t link, LinkState state, const QString& why, Outcome& out);
    void loseOwned(const std::function<bool(const From&)>& which, Outcome& out);
    void staleSamples(const std::set<From>& connected);
    [[nodiscard]] bool commitsEqual(std::uint32_t a, std::uint32_t b) const;

    std::uint64_t m_size = 0;
    std::vector<Link> m_links;
    bool m_kadDead = false;
    std::vector<Key> m_known;   ///< of a proven root
    std::map<From, Proxy> m_proxies;
    std::map<std::uint32_t, From> m_owner;
    std::map<std::uint32_t, std::set<From>> m_flight;
    std::set<std::pair<From, std::uint32_t>> m_samples;   ///< (checker, piece) planned, not here yet
    std::set<std::uint32_t> m_disputes;
    std::map<std::uint32_t, Own> m_own;
    std::set<std::uint32_t> m_ownPlanned;
    HaveElsewhere m_elsewhere;
};

} // namespace eMule::ed3k
