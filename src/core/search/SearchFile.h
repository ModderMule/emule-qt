#pragma once

/// @file SearchFile.h
/// @brief Search result file entry — replaces MFC CSearchFile.
///
/// Represents a single search result from ED2K or Kademlia, with source
/// tracking, spam scoring, and parent/child hierarchy for duplicate grouping.

#include "enodemeta/MetaHash.h"
#include "files/AbstractFile.h"
#include "search/FakeFileDetector.h"
#include "net/Address.h"
#include "search/SearchParams.h"
#include "utils/Opcodes.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <list>
#include <vector>

namespace eMule {

class FileDataIO;

// ---------------------------------------------------------------------------
// Free function: validate search result client IP/port
// ---------------------------------------------------------------------------

/// Returns true if the IP:port pair is valid for a search result source.
[[nodiscard]] bool isValidSearchResultClientIPPort(uint32 ip, uint16 port);

// ---------------------------------------------------------------------------
// SearchFile — a single search result
// ---------------------------------------------------------------------------

class SearchFile : public AbstractFile {
public:
    // --- Nested types ---

    /// Client that provided this search result.
    struct SClient {
        uint32 ip = 0;
        uint16 port = 0;
        uint32 serverIP = 0;
        uint16 serverPort = 0;

        bool operator==(const SClient&) const = default;
    };

    /// Server that returned this search result.
    struct SServer {
        uint32 ip = 0;
        uint16 port = 0;
        uint32 avail = 0;
        bool udpAnswer = false;

        friend bool operator==(const SServer& a, const SServer& b)
        {
            return a.ip == b.ip && a.port == b.port;
        }
    };

    /// eNode meta row (torrent/Usenet/web/container release inside an eD2K answer).
    struct MetaInfo {
        enodemeta::Kind kind = enodemeta::Kind::Unspecified;  ///< from the hash, not the name
        uint8  hashFlags = 0;       ///< enodemeta::HashFlag bits
        uint32 fileIndex = enodemeta::kFileIndexWholeSet32;
        uint64 totalSize = 0;
        uint32 seeders = 0;
        uint32 peers = 0;
        uint32 ageDays = 0;
        uint32 flags = 0;           ///< META_FLAG_* (FT_META_FLAGS)
        QString catalogId;          ///< FT_META_ID, echoed on GetMetaFile
        QString filePath;
        QString indexer;
        QString magnet;
        QString indexerResult;      ///< a configured indexer's row (IndexerResult::id); empty: a server's

        [[nodiscard]] bool isTorrent() const
        {
            return kind == enodemeta::Kind::BtV1 || kind == enodemeta::Kind::BtV2;
        }
        [[nodiscard]] bool isNzb() const { return kind == enodemeta::Kind::Nzb; }
        [[nodiscard]] bool isWeb() const { return kind == enodemeta::Kind::Web; }
        [[nodiscard]] bool isContainer() const { return kind == enodemeta::Kind::Container; }
        /// A torrent with no fetchable metafile: the magnet is all there is.
        [[nodiscard]] bool isMagnetOnly() const { return isTorrent() && (flags & META_FLAG_MAGNET_ONLY) != 0; }
    };

    /// Whether this file is known locally.
    enum class KnownType : uint8 {
        NotDetermined,
        Shared,
        Downloading,
        Downloaded,
        Cancelled,
        Unknown
    };

    // --- Construction ---

    SearchFile() = default;

    /// Deserialize from a network packet (ED2K search result).
    SearchFile(FileDataIO& data, bool optUTF8,
               uint32 serverIP = 0, uint16 serverPort = 0,
               const QString& directory = {},
               bool kadResult = false);

    /// Copy constructor from an existing SearchFile (for child creation).
    explicit SearchFile(const SearchFile* other);

    ~SearchFile() override = default;

    // --- AbstractFile override ---
    void updateFileRatingCommentAvail(bool forceUpdate = false) override;

    // --- Source counts ---

    /// ED2K: additive. Kad: max.
    void addSources(uint32 count);
    void addCompleteSources(uint32 count);
    void setSourceCount(uint32 count) { m_sourceCount = count; }
    void setCompleteSourceCount(uint32 count) { m_completeSourceCount = count; }

    [[nodiscard]] uint32 sourceCount() const { return m_sourceCount; }
    [[nodiscard]] uint32 completeSourceCount() const { return m_completeSourceCount; }

    /// Is file complete? ED2K: checks complete sources. Kad: returns -1 (unknown).
    [[nodiscard]] int isComplete() const;

    // --- Kad publish info ---

    /// Results for this name disagreed on the AICH root; none is taken any more.
    [[nodiscard]] bool hasFoundMultipleAICH() const { return m_multipleAICHFound; }
    void setFoundMultipleAICH() { m_multipleAICHFound = true; }

    /// Kad nodes that answered with this row's AICH root. A root known only from
    /// them is their claim, not a fact: a download takes it as votes.
    [[nodiscard]] const std::vector<Address>& aichVoters() const { return m_aichVoters; }
    void addAICHVoter(const Address& from);
    void clearAICHVoters() { m_aichVoters.clear(); }
    /// The root (also) came with a server or client answer.
    [[nodiscard]] bool isAICHVouchedDirectly() const { return m_aichVouchedDirectly; }
    void setAICHVouchedDirectly() { m_aichVouchedDirectly = true; }

    [[nodiscard]] uint32 kadPublishInfo() const { return m_kadPublishInfo; }
    void setKadPublishInfo(uint32 val) { m_kadPublishInfo = val; }

    // --- Client/server lists ---

    [[nodiscard]] const std::list<SClient>& clients() const { return m_clients; }
    /// MFC GetClientsCount; the reporting client is already in the list here.
    [[nodiscard]] int clientsCount() const { return static_cast<int>(m_clients.size()); }
    [[nodiscard]] const std::list<SServer>& servers() const { return m_servers; }

    void addClient(const SClient& client);
    void addServer(const SServer& server);
    /// The answer came over UDP (MFC bServerUDPAnswer): what the spam rating looks at.
    void markServersUdpAnswer();

    // --- Directory ---

    [[nodiscard]] const QString& directory() const { return m_directory; }
    void setDirectory(const QString& dir) { m_directory = dir; }

    // --- Spam ---

    [[nodiscard]] uint32 spamRating() const { return m_spamRating; }
    void setSpamRating(uint32 val) { m_spamRating = val; }
    [[nodiscard]] bool isConsideredSpam() const { return m_spamRating >= SEARCH_SPAM_THRESHOLD; }

    // --- Known type ---

    [[nodiscard]] KnownType knownType() const { return m_knownType; }
    void setKnownType(KnownType t) { m_knownType = t; }

    // What the seen-files index knew when this result came in (SeenFileIndex):
    // whether the file had turned up before this search, under how many names,
    // and when first. All zero when the index is off.
    [[nodiscard]] bool seenBefore() const { return m_seenBefore; }
    [[nodiscard]] int seenNames() const { return m_seenNames; }
    [[nodiscard]] qint64 firstSeen() const { return m_firstSeen; }
    void setSeen(bool before, int names, qint64 firstSeen)
    {
        m_seenBefore = before;
        m_seenNames = names;
        m_firstSeen = firstSeen;
    }

    /// The names the index had on record for the hash (fake-file check).
    [[nodiscard]] const QStringList& seenNameList() const { return m_seenNameList; }
    void setSeenNameList(const QStringList& names) { m_seenNameList = names; }

    // --- Fake-file verdict (SearchList::assess; top-level rows only) ---

    [[nodiscard]] bool hasFakeVerdict() const { return m_hasFakeVerdict; }
    [[nodiscard]] const FakeFileVerdict& fakeVerdict() const { return m_fakeVerdict; }
    void setFakeVerdict(const FakeFileVerdict& verdict)
    {
        m_fakeVerdict = verdict;
        m_hasFakeVerdict = true;
    }

    // --- Search identity ---

    [[nodiscard]] uint32 searchID() const { return m_searchID; }
    void setSearchID(uint32 id) { m_searchID = id; }

    /// SearchList stamp of the last change to this row or one of its names.
    [[nodiscard]] uint64 changeSeq() const { return m_changeSeq; }
    void setChangeSeq(uint64 seq) { m_changeSeq = seq; }

    /// A peer's shared file it can show preview frames of (MFC IsPreviewPossible).
    [[nodiscard]] bool isPreviewPossible() const { return m_previewPossible; }
    void setPreviewPossible(bool possible) { m_previewPossible = possible; }
    [[nodiscard]] bool isKadResult() const { return m_kadResult; }
    void setKadResult(bool val) { m_kadResult = val; }

    // --- eNode meta rows ---

    /// Hash parsed as an eNode meta hash (and its tags agreed).
    [[nodiscard]] bool isMetaResult() const { return m_meta.kind != enodemeta::Kind::Unspecified; }
    [[nodiscard]] const MetaInfo& meta() const { return m_meta; }
    /// Found by a configured indexer (IndexerBlend); set here, never read from a packet.
    void setIndexerResult(const QString& id) { m_meta.indexerResult = id; }
    /// No server named it: its file comes from the indexer alone. Never a candidate file, the
    /// indexer may be a private tracker.
    [[nodiscard]] bool isIndexerOnly() const { return !m_meta.indexerResult.isEmpty() && m_servers.empty(); }
    /// Meta row whose tags contradict its hash, or of an unknown scheme version —
    /// the search list drops these (enodemeta plan §8.1).
    [[nodiscard]] bool isInvalidMetaResult() const { return m_metaInvalid; }

    // --- ed3k rows (an ed3k keyword search, src/ed3k/Ed3kSearch) ---

    /// An ed3k file: its 32-byte root (the hash is its first 16 bytes), the MD4 its
    /// publisher named (empty: none). GetSearchResults shows it as metaKind 7.
    void setEd3k(const QByteArray& root, const QByteArray& ed2k) { m_ed3kRoot = root; m_ed3kEd2k = ed2k; }
    [[nodiscard]] bool isEd3kResult() const { return m_ed3kRoot.size() == 32; }
    [[nodiscard]] const QByteArray& ed3kRoot() const { return m_ed3kRoot; }
    [[nodiscard]] const QByteArray& ed3kEd2k() const { return m_ed3kEd2k; }
    /// The node ID (16 B) of the record's publisher; empty: none (judged by filter lists).
    void setEd3kPublisher(const QByteArray& id) { m_ed3kPublisher = id; }
    [[nodiscard]] const QByteArray& ed3kPublisher() const { return m_ed3kPublisher; }
    /// An ed3k set ("ed3k Folder", file-set.md §3): the files in it and their size, as its
    /// publisher says; 0: a plain file.
    void setEd3kSet(uint32 files, uint64 size) { m_ed3kSetFiles = files; m_ed3kSetSize = size; }
    [[nodiscard]] uint32 ed3kSetFiles() const { return m_ed3kSetFiles; }
    [[nodiscard]] uint64 ed3kSetSize() const { return m_ed3kSetSize; }
    /// What the followed ed3k filter lists said (filter-list.md §3); verdict 0: nothing.
    struct Ed3kJudged {
        int verdict = 0;          ///< 1 fake, 2 harmful, 3 spam, 4 good
        bool hidden = false;      ///< a list (or the own one) hides it: kept, shown on request
        bool own = false;         ///< the user's own verdict
        bool shown = false;       ///< the user chose to show it anyway
        bool disagree = false;    ///< lists disagree: marked only
        QString by;               ///< the list's title or label; empty for the own
        QString reason;
        bool operator==(const Ed3kJudged&) const = default;
    };
    void setEd3kJudged(const Ed3kJudged& j) { m_ed3kJudged = j; }
    [[nodiscard]] const Ed3kJudged& ed3kJudged() const { return m_ed3kJudged; }

    /// A server result the server itself found on Kad or a web page (FT_META_NETWORK):
    /// an ordinary eD2K file, downloadable like any other. Not a result of our own Kad
    /// search — that is isKadResult().
    [[nodiscard]] bool isKadOrigin() const { return m_kadOrigin; }
    void setKadOrigin(bool val) { m_kadOrigin = val; if (!val) m_webOrigin = false; }
    /// A Kad-origin row a web page offered (FT_META_NETWORK 5): web badge, not Kad's.
    [[nodiscard]] bool isWebOrigin() const { return m_webOrigin; }
    void setWebOrigin(bool val) { m_webOrigin = val && m_kadOrigin; }

    /// Who answered with this eD2K file, for the Networks column. Kad: isKadResult().
    enum Origin : uint8 {
        OriginServer = 0x01,   ///< the connected server, or a server's Meta API
        OriginGlobal = 0x02,   ///< other servers, asked over UDP
        OriginClient = 0x04,   ///< a peer's shared file list
        OriginKad    = 0x08,   ///< our own Kad search
    };
    [[nodiscard]] uint8 origins() const { return m_origins; }
    void addOrigins(uint8 bits) { m_origins |= bits; }

    /// Every answer reports the same network-wide count (Kad search, torrent swarm,
    /// Kad-origin row, ed3k row with the counts of all publishers): answers are maxed, never summed.
    [[nodiscard]] bool hasNetworkWideSources() const { return m_kadResult || m_kadOrigin || isMetaResult() || isEd3kResult(); }

    /// Audio languages an indexer or an ed3k publisher states ("fr", "pt-BR"); unverified.
    [[nodiscard]] const QStringList& audioLanguages() const { return m_audioLanguages; }
    void addAudioLanguages(const QStringList& stated);
    /// Subtitle languages an indexer or an ed3k publisher states; unverified.
    [[nodiscard]] const QStringList& subtitleLanguages() const { return m_subtitleLanguages; }
    void addSubtitleLanguages(const QStringList& stated);
    /// "1080p": an indexer's word, goes before the name's (videoResolutionOf); empty = not stated.
    [[nodiscard]] const QString& statedResolution() const { return m_statedResolution; }
    void setStatedResolution(const QString& resolution) { m_statedResolution = resolution; }
    /// {"2160p", "DV", "HDR"}: from the name and statedResolution().
    [[nodiscard]] QStringList videoQuality() const;

    // --- GUI parent/child hierarchy ---

    [[nodiscard]] SearchFile* listParent() const { return m_listParent; }
    void setListParent(SearchFile* parent) { m_listParent = parent; }

    [[nodiscard]] uint32 listChildCount() const { return static_cast<uint32>(m_listChildren.size()); }
    [[nodiscard]] const std::list<SearchFile*>& listChildren() const { return m_listChildren; }
    void addListChild(SearchFile* child) { m_listChildren.push_back(child); }

    [[nodiscard]] bool isListExpanded() const { return m_listExpanded; }
    void setListExpanded(bool val) { m_listExpanded = val; }

    // --- Name without keywords (for spam detection) ---

    [[nodiscard]] const QString& nameWithoutKeywords() const { return m_nameWithoutKeywords; }
    void setNameWithoutKeywords(const QString& name) { m_nameWithoutKeywords = name; }

    // --- Persistence ---

    void storeToFile(FileDataIO& file) const;

private:
    /// Convert old-style string-named ED2K tags to numeric-named equivalents.
    static void convertED2KTag(Tag& tag);

    /// Classify by hash, cross-check the FT_META_* tags, strip the name prefix.
    void resolveMeta(bool hadKindTag, uint8 tagKind, bool hadVersionTag, uint8 tagVersion,
                     bool hadIndexTag);

    /// Drop the "[kad …] " name prefix of a Kad-origin row; the icon says it instead.
    void stripKadPrefix();

    // Data members
    std::list<SClient>   m_clients;
    std::list<SServer>   m_servers;
    std::list<SearchFile*> m_listChildren;
    QString m_directory;
    QString m_nameWithoutKeywords;
    SearchFile* m_listParent = nullptr;
    uint32 m_sourceCount = 0;
    uint32 m_completeSourceCount = 0;
    uint32 m_kadPublishInfo = 0;
    bool m_multipleAICHFound = false;
    bool m_aichVouchedDirectly = false;
    std::vector<Address> m_aichVoters;
    uint32 m_searchID = 0;
    uint64 m_changeSeq = 0;
    uint32 m_spamRating = 0;
    uint32 m_clientID = 0;
    uint16 m_clientPort = 0;
    bool m_previewPossible = false;
    KnownType m_knownType = KnownType::NotDetermined;
    bool m_seenBefore = false;
    int m_seenNames = 0;
    qint64 m_firstSeen = 0;
    QStringList m_seenNameList;
    FakeFileVerdict m_fakeVerdict;
    bool m_hasFakeVerdict = false;
    bool m_kadResult = false;
    bool m_listExpanded = false;
    MetaInfo m_meta;
    bool m_metaInvalid = false;
    bool m_kadOrigin = false;
    bool m_webOrigin = false;
    uint8 m_origins = 0;
    QByteArray m_ed3kRoot;   ///< ed3k row: 32 B root; empty otherwise
    QByteArray m_ed3kEd2k;
    QByteArray m_ed3kPublisher;
    uint32 m_ed3kSetFiles = 0;
    uint64 m_ed3kSetSize = 0;
    Ed3kJudged m_ed3kJudged;
    QStringList m_audioLanguages;
    QStringList m_subtitleLanguages;
    QString m_statedResolution;
};

} // namespace eMule
