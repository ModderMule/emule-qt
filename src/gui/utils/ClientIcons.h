#pragma once

/// @file ClientIcons.h
/// @brief Client software icon (MFC GetDisplayImage) for every list showing peers.

#include <QByteArray>
#include <QCborArray>
#include <QCborMap>
#include <QIcon>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariant>

#include <optional>

namespace eMule {

/// "Plus" variants mean the client has credit (scoreRatio > 1.0). Friends keep
/// the software icon with a small friend badge at the bottom-right.
[[nodiscard]] QIcon clientSoftwareIcon(int softwareId, bool hasCredit, bool isFriend);

/// The torrent/usenet/hoster join an ed3k transfer belongs to (Ed3kJoinBase tag).
enum class Ed3kJoin { None, Torrent, Usenet, Hoster };
/// "torrent", "usenet", "hoster" → the join; anything else None.
[[nodiscard]] Ed3kJoin ed3kJoinOf(const QString& tag);

/// ed3k node: the eMule client icon with a Mars-red mane (no MFC original).
/// @p anonymous: the transfer runs on our anonymous key (hops.md §1), drawn as a grey
/// shadow. Says nothing about the peer's key. @p join: that network's icon as a badge.
[[nodiscard]] QIcon ed3kClientIcon(bool anonymous = false, Ed3kJoin join = Ed3kJoin::None);
/// The eD2K network's blue globe (the Kad window's icon); eD2K's Kad has the same.
[[nodiscard]] QIcon ed2kNetworkIcon();
/// The ed3k network's red globe; @p anonymous: greyed. Not cached.
[[nodiscard]] QIcon ed3kNetworkIcon(bool anonymous = false);

/// Tooltip line for an ed3k row: "ed3k, anonymous key, for a torrent".
[[nodiscard]] QString ed3kNetworkText(bool anonymous, Ed3kJoin join);

/// A client of a torrent/usenet/hoster job's own network (a BitTorrent peer, a news server,
/// a hoster) in the Transfers Downloading list: that network's icon.
[[nodiscard]] QIcon networkClientIcon(Ed3kJoin network);
/// The resource path of networkClientIcon (badges); None: empty.
[[nodiscard]] QString networkIconPath(Ed3kJoin network);
/// "BitTorrent", "Usenet", "Hoster"; None: empty.
[[nodiscard]] QString networkName(Ed3kJoin network);

/// One other name of an ed3k root ("aliases" entry: network, name, id): "Torrent: <name> (btih:…)".
[[nodiscard]] QString ed3kAliasText(const QCborMap& alias);
/// One "ed3kJoins" row (Ed3kUploadsBridge::joinsOf: network, state, reason, key, jobs) as a
/// line: "BitTorrent: Skipped (the file is under the anonymous key; BitTorrent is off under …)".
[[nodiscard]] QString ed3kJoinText(const QCborMap& join);
/// Every row of @p joins, one per line; empty: none.
[[nodiscard]] QString ed3kJoinsText(const QCborArray& joins);

/// An ed3k source of a torrent/usenet/hoster job (Ed3kUploadsBridge::jobSources row): a
/// peer row in the Torrents, Usenet and Hoster tabs.
struct Ed3kJobSource {
    QString key;        ///< userHash: unique per row
    QString name;       ///< nick, else the node ID's start
    QString software;
    QString address;    ///< "addr:port"; empty: not known (relayed, anonymous key)
    QString cc;         ///< address's country code
    QString fileName;   ///< the job's file it serves
    QString state;      ///< "Downloading" / "OnQueue"
    qint64 rate = 0;
    qint64 received = 0;
    int have = 0;       ///< its pieces of ours
    int pieces = 0;
    QByteArray parts;   ///< per 4 MiB piece, sourcePartMap codes (0 lacks, 1 both, 2 it has, 3 asked, 4 receiving)
    bool anonymous = false;
    Ed3kJoin join = Ed3kJoin::None;

    [[nodiscard]] static Ed3kJobSource fromCbor(const QCborMap& m);
    [[nodiscard]] QIcon icon() const { return ed3kClientIcon(anonymous, join); }
    [[nodiscard]] QString addressText() const;   ///< address, else "(hidden)"
    [[nodiscard]] QString stateText() const;     ///< "Downloading" / "On Queue"
    [[nodiscard]] QString toolTip() const;       ///< network line, client, file

    [[nodiscard]] bool operator==(const Ed3kJobSource&) const = default;
};

/// A buddy link: the Kad buddy of eD2K, a relay of ed3k (§9.4).
/// Served: a LowID client / leaf we relay for. Ours: it keeps us reachable.
/// ServedV4 / V6 / Both: ed3k, the family of the relay link.
enum class BuddyRole : quint8 { None, Served, Ours, ServedV4, ServedV6, ServedBoth };
/// IPC "buddy": "served", "served4", "served6", "served46", "ours"; else None.
[[nodiscard]] BuddyRole buddyRoleOf(const QString& token);
/// @p base with the role's icon right of it; None: @p base.
[[nodiscard]] QIcon withBuddyIcon(const QIcon& base, BuddyRole role);
/// Tooltip line of the second icon; None: empty.
[[nodiscard]] QString buddyText(BuddyRole role, bool ed3k);

/// The I2P icon: I2P torrent peers, the Options > BitTorrent > I2P page.
[[nodiscard]] QIcon i2pIcon();

/// MFC's five source state icons, in its image-list order
/// (DownloadListCtrl.cpp:181-185).
enum class SourceStateIcon { Downloading, OnQueue, Connecting, NoNeededOrFull, Unknown };

/// Which of them a source row shows (MFC DownloadListCtrl.cpp:569-594).
/// @param stateToken the daemon's download state token ("OnQueue", ...)
[[nodiscard]] SourceStateIcon sourceStateIconKind(const QString& stateToken, bool remoteQueueFull,
                                                  bool a4af);
[[nodiscard]] QIcon sourceStateIcon(SourceStateIcon kind);

/// Two 16 px icons side by side, 20 px apart as MFC draws them. @p first may be a pair.
[[nodiscard]] QIcon iconPair(const QIcon& first, const QIcon& second);

/// The network of a candidate file (#320): a same-size, like-named file of another network
/// feeding a download once its hash proved it.
enum class CandidateNet : quint8 { Ed2k, Ed3k, Torrent };
/// IPC "ed2k", "ed3k", "torrent"; else nullopt.
[[nodiscard]] std::optional<CandidateNet> candidateNetOf(const QString& token);
/// Candidate client icon: its network's icon with a badge, amber "?" under test, green check
/// once proven.
[[nodiscard]] QIcon candidateClientIcon(CandidateNet net, bool proven);
/// "Candidate file (BitTorrent), proven".
[[nodiscard]] QString candidateText(CandidateNet net, bool proven);

/// One "candidates" entry of a download or torrent row (Ed3kBridge::appendCandidates).
struct TransferCandidate {
    CandidateNet net = CandidateNet::Ed2k;
    bool proven = false;
    QString name;
    qint64 bytes = 0;
    bool active = false;   ///< sending now

    /// Unknown networks left out.
    [[nodiscard]] static QList<TransferCandidate> listOf(const QCborArray& list);

    [[nodiscard]] bool operator==(const TransferCandidate&) const = default;
};
/// Tooltip lines of a row's candidates: one per candidate with its name; empty: none.
[[nodiscard]] QString candidatesText(const QList<TransferCandidate>& list);

/// One network a transfer runs on (Networks column of Transfers and Torrents, #261).
/// Public/I2p: the transports a torrent may use; Ed3kAnon: ed3k under our anonymous key.
/// Cand*: a candidate file of that network feeds it (#320), proven; Cand*Test: under test.
enum class TransferNet : quint8 { Ed2k, Ed3k, Ed3kAnon, Torrent, Usenet, Hoster, Public, I2p, CandEd2k, CandEd3k, CandTorrent,
                                 CandEd2kTest, CandEd3kTest, CandTorrentTest, Kad, Web };   // the last two: search results only
/// The Networks column entry of a candidate.
[[nodiscard]] TransferNet transferNetOf(CandidateNet net, bool proven);
/// @p nets with one entry per candidate network of @p list, proven if one of them is. An ed3k
/// candidate is the joint root itself: takes the place of the plain ed3k entry.
void appendCandidateNets(QList<TransferNet>& nets, const QList<TransferCandidate>& list);
/// The network of a torrent/usenet/hoster job; None: nullopt.
[[nodiscard]] std::optional<TransferNet> transferNetOf(Ed3kJoin network);
/// Network tags ("ed2k", "torrent", ...) of a core row's list.
[[nodiscard]] QStringList networkTags(const QCborArray& list);
/// @p nets with the networks of @p tags not in there yet: eD2K, BitTorrent, Usenet, hoster.
void appendNetworks(QList<TransferNet>& nets, const QStringList& tags);
/// @p nets side by side, 16 px each (cached). Empty: a null icon.
[[nodiscard]] QIcon transferNetsIcon(const QList<TransferNet>& nets);
/// "eD2K, ed3k": tooltip and sort text of the same.
[[nodiscard]] QString transferNetsText(const QList<TransferNet>& nets);
/// A Networks column cell: icons, or names with Display > "Show network names instead of icons";
/// the names as tooltip and sort text either way. @p names: another wording than transferNetsText.
[[nodiscard]] QVariant transferNetsCell(const QList<TransferNet>& nets, int role, const QString& names = {});

} // namespace eMule
