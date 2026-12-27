#pragma once

/// @file Ed3kSets.h
/// @brief Followed file sets (file-set.md §2.3, §5.3; hidden-set.md; multi-author-set.md):
/// the user's subscriptions to sets that change, their members downloaded through
/// Ed3kDownloads into <incoming>/<set name>/<member path>.
///
/// - follow(link): an `ed3k:set` link with `id` (setFollow, the version held handed in after a
///   restart), with `s`/`paid=1` (setFollowHidden, with `s` the version held too; the link is
///   a credential: kept owner-only, never logged), with `b3`+`sz` (setFollowPinned, chaintube.md §3.2: no newer head).
/// - The engine follows with SetPolicy::Ask: the manifest events only. Which members and
///   when is decided here (§2.3: the user chooses members before downloads start; §5.3 "ask,
///   or download" per set): Policy::Download takes every new version at once, its new members
///   those of the file types (filter); Policy::Browse keeps a version pending and tells the
///   GUI (newVersion) until applyVersion(), its new members unticked.
/// - Filter: the user's file types, else the author's (FileSet.exts, §5.3), else
///   defaultSetFileTypes(). Members are decided once, when first seen (path and root, `known`).
/// - Members download one at a time per set, in the manifest's order (file-set.md §4.2; the
///   core keeps one file stream per uploader): added paused, resumed in turn.
/// - The selection is the members left out (skipped paths); anything else, new members too,
///   is downloaded. Nothing is deleted or overwritten (§5.3): a member whose file is there
///   with its size is not downloaded again; a dropped member's file stays.
/// - Inner sets (SetInner) and mounts (SetMount, then the mounted set's SetManifest) are
///   shown and downloaded as subfolders; open parts (SetPart) are listed and downloaded on
///   the user's word (setPartDownload → SetMember → a download at `local`).
/// - Only the Set* events of its own topics are taken (Ed3kNames follows website sets, the
///   cores of name and filter lists follow theirs).
/// - The engine follows once the node has contacts (a HEAD search without any waits 5 min).
/// - Key (hops.md §1): a set is followed under Ed3kHide::keyForUse() at follow() and keeps
///   that key ("anon" in sets.json); one of the anonymous key is followed only while hiding
///   runs (nothing falls back to the node key), its events come keyed.
/// - Persisted: Config/ed3k/sets.json (links, policy, selection, versions; owner-only) and
///   the manifests in Config/ed3k/sets/<root hex>.manifest; followed again at each start.
///
/// - Paid sets (subscription.md §8): a `paid=1` link (scope kind 3) and a catalogue whose
///   manifest has an offer (kind 2) are followed in Ed3kPaid (setPaid), which buys the pass;
///   keys arriving follow a hidden paid set again so its version opens.
/// - A mount's new version under Policy::Browse waits like a version (pendingMounts) until
///   applyVersion().
///
/// - The GUI's "ed3k Folder" (as a torrent is added): open(link) / openFile(manifest) make a
///   draft: fetched and shown, nothing saved nor downloaded; accept() takes it with the files
///   ticked, a folder and a category, unfollow() drops it (by itself after kDraftMs).
/// - An `ed3k:file` link of a manifest, or a .ed3kset file: one with a key and an id goes on as
///   a pinned set; an unsigned one is kept as it is (Link::fileOnly: no topic, its inner sets
///   fetched by Ed3kManifestFiles).
/// - A file named at several paths of a set downloads once, its other places are copies.
///
/// was: ToDo: paid sets (`paid=1`) need a pass (subscription.md), out of scope; followed like a
/// hidden set, nothing opens without the pass. (done: Ed3kPaid)
/// was: ToDo: the sealed members of a paid catalogue (§8.1 `epoch`) are downloaded sealed; they are
/// not opened with the epoch key yet. (done: downloaded sealed into <set>/.sealed/<wire name>,
/// kept and shared there; opened into the member's path with Engine::paidMemberKey and
/// ed3k_sealed_read_at (Ed3kSealedOpener); no key yet: paidWantKeys, again on the keys. A
/// hidden set's `sealed` members (hidden-set.md §4.2) the same with k_data of its link)
/// was: ToDo: a hidden set's version held is not handed in after a restart (the core wants the
/// sealed manifest, SetManifest gives the plain one): the newest is fetched again, members
/// already there are not downloaded again. (done: the plain file with the sealed root is
/// taken since packmule batch 13; a paid hidden set still takes none)
/// - Batch 15 #12 (hidden-set.md §4.2, subscription.md §8.1 MUST): the opened plain copy of a
///   sealed member is never shared: its path goes to plainCopies() (Config/ed3k/plain.json)
///   before it is written; the share list, Ed3kShared and the completed-download hook refuse it.

#include "Ed3kFfi.h"
#include "Ed3kSetManifest.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace eMule::ed3k {

class Ed3kSession;
class Ed3kDownloads;
class Ed3kManifestFiles;
class Ed3kPaid;
class Ed3kSealedOpener;
class Ed3kPlainCopies;

class Ed3kSets : public QObject {
    Q_OBJECT

public:
    /// Browse: nothing downloads unless ticked; Download: new members of the filter's types at once
    enum class Policy : int { Browse = 0, Download = 1 };
    /// What a member of the shown version is here.
    /// Locked: a sealed member downloaded, waiting for the key to open it (subscription.md §8.1)
    enum class MemberState : int { Skipped = 0, Waiting = 1, Downloading = 2, Complete = 3, Failed = 4, Paused = 5, Locked = 6 };

    struct Member {
        QString path;             ///< in the set, "/" between components
        ::ed3k::Root root;
        std::uint64_t size = 0;
        bool skipped = false;
        MemberState state = MemberState::Waiting;
        std::uint64_t done = 0;
        QString local;            ///< the file here
    };
    struct Part {
        ::ed3k::Key32 author{};
        std::uint64_t seq = 0;
        QString dir;
        QString name;
        int files = 0;
        std::uint64_t size = 0;
    };
    /// A set as the GUI shows it.
    struct Info {
        std::uint32_t id = 0;
        QString link;             ///< empty for a hidden set (a credential)
        QString title;
        QString authorKey;        ///< 64 hex digits; empty: none (hidden)
        bool hidden = false;
        bool pinned = false;
        bool followed = false;    ///< the engine follows it now
        Policy policy = Policy::Browse;
        QStringList exts;            ///< the filter in use (empty: every file)
        bool extsByUser = false;     ///< set by the user; else the author's or the default
        QStringList authorExts;      ///< FileSet.exts of the version shown (§5.3)
        bool dirByUser = false;      ///< the folder chosen by the user (else <incoming>/<title>)
        std::optional<std::uint64_t> seq;          ///< the version applied
        std::optional<std::uint64_t> pendingSeq;   ///< a newer one waiting for the user
        QStringList added, changed, removed;       ///< of the pending version against the applied
        QString dir;
        QString error;            ///< not localized: a log line
        std::vector<Member> members;               ///< of the pending version when there is one
        std::vector<Part> parts;
        std::uint64_t totalSize = 0;
        QStringList pendingMounts;   ///< mounts with a new version waiting for the user (Ask)
        QString paidScope;           ///< 32 hex digits of a paid set's scope; empty = not paid
        ::ed3k::KeyKind key = ::ed3k::KeyKind::Node;   ///< followed under (hops.md §1)
        bool draft = false;          ///< open in the add dialog, not taken yet
        bool canUpdate = false;      ///< newer versions may come, or could be asked for
        int category = 0;
        int listState = 0;           ///< ListState
    };
    /// Where the list of files (the first version) of a set is. NotFound: the last check had
    /// none; the engine asks again after FOLLOW_MIN_S..FOLLOW_S (file-set.md §5.3).
    enum class ListState : int { Here = 0, Searching = 1, NotFound = 2 };
    /// What the user chose in the add dialog.
    struct Choice {
        QStringList skipped;         ///< paths left out
        QString parentDir;           ///< the set's folder goes below it; empty: incoming
        int category = 0;
        bool keepUpdated = false;    ///< new versions download by themselves, every file type
        bool paused = false;
    };
    struct Opened {
        std::uint32_t id = 0;
        bool existed = false;        ///< followed already: not a draft
    };
    /// A set's row in Transfers: what the manifest says, no disk read.
    struct Folder {
        QString title;
        QString dir;
        int files = 0;               ///< chosen
        std::uint64_t size = 0;      ///< of them, a file at several paths once
        int category = 0;
        int priority = 1;
        ::ed3k::KeyKind key = ::ed3k::KeyKind::Node;
        ListState list = ListState::Here;
        bool startPaused = false;    ///< its files come paused (list not here yet)
        qint64 takenAt = 0;          ///< unix s; 0: not known
    };
    /// A draft nobody decided about goes after this
    static constexpr int kDraftMs = 30 * 60 * 1000;

    /// @p configDir: Config/ (ed3k/sets.json and ed3k/sets/ below it), loaded here.
    Ed3kSets(Ed3kSession& session, Ed3kDownloads& downloads, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kSets() override;

    /// The directory below which every set gets its own folder.
    void setIncomingDir(const QString& dir) { m_incomingDir = dir; }
    /// Paid sets are followed there (null: they are followed as hidden sets only).
    void setPaid(Ed3kPaid* paid);

    /// Follows the set of an `ed3k:set` link. The error is user-visible (localized).
    /// @p exts: the user's file types (nullopt: the author's or the default); @p dir: the
    /// folder (empty: <incoming>/<title>).
    std::expected<std::uint32_t, QString> follow(const QString& link, Policy policy, const std::optional<QStringList>& exts = std::nullopt,
                                                 const QString& dir = {});
    /// The set of a link (`ed3k:set`, or `ed3k:file` of a manifest) for the add dialog: a draft,
    /// or the one followed already. The error is user-visible.
    std::expected<Opened, QString> open(const QString& link);
    /// The same for the bytes of a .ed3kset file.
    std::expected<Opened, QString> openFile(const QByteArray& manifest, const QString& name);
    /// The same for a manifest found in a search: its root (32 bytes) and size.
    std::expected<Opened, QString> openFound(const QByteArray& root, std::uint64_t size, const QString& name);
    /// Takes an opened set: the files not left out download. Its list of files still on the
    /// way: all of them once it is there.
    std::expected<void, QString> accept(std::uint32_t id, const Choice& choice);
    [[nodiscard]] std::optional<Folder> folder(std::uint32_t id) const;
    /// The sets taken for download whose list of files is not here yet.
    [[nodiscard]] std::vector<std::uint32_t> awaited() const;
    /// Pause/Resume of an awaited set: how its files are added once the list is here.
    bool setStartPaused(std::uint32_t id, bool paused);
    /// The id of an owner tag (ownerOf); 0: none.
    [[nodiscard]] static std::uint32_t idOfOwner(const QString& owner);
    /// The user cancelled or deleted a member: left out from now on.
    void leaveOut(std::uint32_t id, const ::ed3k::Root& root);
    /// For the members to come (the running ones are the caller's).
    bool setCategory(std::uint32_t id, int category);
    /// The category list was reordered or trimmed (remapCategoryIndex)
    void remapCategories(const QHash<std::uint32_t, std::uint32_t>& oldToNew);
    bool setPriority(std::uint32_t id, int priority);
    /// Manifests fetched for a look (a search row's file list).
    [[nodiscard]] Ed3kManifestFiles& manifests() const { return *m_files; }
    bool unfollow(std::uint32_t id);
    /// To Download: the members chosen again by the filter (those here or downloading stay).
    bool setPolicy(std::uint32_t id, Policy policy);
    /// The user's file types (nullopt: back to the author's or the default); with Download
    /// the members are chosen again as setPolicy does.
    bool setFilter(std::uint32_t id, const std::optional<QStringList>& exts);
    /// The folder of the set (empty: the default). Files there are moved along; refused while
    /// a member downloads or when they cannot be moved. The error is user-visible.
    std::expected<void, QString> setFolder(std::uint32_t id, const QString& dir);
    /// The members left out (paths); the others of the version applied are downloaded.
    bool setSkipped(std::uint32_t id, const QStringList& paths);
    /// Takes the pending version (Ask), or downloads what the selection wants of the applied one.
    bool applyVersion(std::uint32_t id);
    /// Downloads the files of the open parts of @p author (nullopt: of every author).
    bool downloadParts(std::uint32_t id, const std::optional<::ed3k::Key32>& author);

    [[nodiscard]] std::vector<Info> list() const;
    [[nodiscard]] std::optional<Info> info(std::uint32_t id) const;
    /// The author key of the followed, not hidden set whose version (applied or pending) has
    /// the manifest @p root; nullopt: no such manifest known (filter-list.md §1, ruling #18).
    [[nodiscard]] std::optional<::ed3k::Key32> authorOfManifest(const ::ed3k::Root& root) const;
    [[nodiscard]] bool isRunning() const;

    /// #12: the opened plain copies, never shared.
    [[nodiscard]] Ed3kPlainCopies& plainCopies() const { return *m_plain; }

    /// The owner tag of a set's member downloads.
    [[nodiscard]] static QString ownerOf(std::uint32_t id);
    /// `ed3k:set?key=…&id=…` of a set (base32, file-set.md §5.4).
    [[nodiscard]] static QString setLink(const ::ed3k::Key32& key, const QByteArray& id, const QString& name = {});
    /// setLink() of one version (chaintube.md §3.1): its manifest's root and size
    [[nodiscard]] static QString pinnedLink(const ::ed3k::Key32& key, const QByteArray& id, const ::ed3k::Root& root, std::uint64_t size,
                                            const QString& name = {});
    /// The key and id of an `ed3k:set` link of an open set; nullopt: none, or hidden.
    [[nodiscard]] static std::optional<std::pair<::ed3k::Key32, QByteArray>> openSetOf(const QString& link);
    /// The version applied of the followed set (@p key, @p id) (multi-author-set.md §2: what a
    /// mount names): manifest root and size, files and their size; nullopt: none held.
    struct HeldVersion {
        ::ed3k::Root root;
        std::uint64_t size = 0;
        std::uint32_t files = 0;
        std::uint64_t total = 0;
    };
    [[nodiscard]] std::optional<HeldVersion> heldVersion(const ::ed3k::Key32& key, const QByteArray& id) const;
    [[nodiscard]] QString statePath() const;
    /// Asked before an engine follow under the node key ends: true, someone else (a website,
    /// Ed3kNames) uses it and keeps it. @p pinned: the set dropped was pinned to a version.
    using FollowUser = std::function<bool(const ::ed3k::Topic& topic, bool pinned)>;
    void setFollowUser(FollowUser user) { m_followUser = std::move(user); }

signals:
    /// Something of the list changed (a version, a member's state); coalesced.
    void changed();
    /// A newer version of a set with Policy::Browse waits for the user.
    void newVersion(std::uint32_t id, const QString& title, quint64 seq, const QStringList& added, const QStringList& changedPaths,
                    const QStringList& removed);

private:
    struct Link {
        ::ed3k::Key32 key{};
        QByteArray id;
        bool hidden = false;
        bool paid = false;        ///< `paid=1` (subscription.md §8.3)
        std::optional<::ed3k::Root> b3;
        std::uint64_t sz = 0;
        QString name;
        bool fileOnly = false;    ///< an `ed3k:file` link of a manifest: b3 and sz alone
    };
    /// The chosen members of the applied version, worked out once per change.
    struct Wanted {
        int files = 0;
        std::uint64_t size = 0;
        bool sealed = false;
        /// files named at several paths
        std::map<::ed3k::Root, QStringList> twins;
        std::map<::ed3k::Root, std::uint64_t> twinSizes;
    };
    struct Version {
        ::ed3k::Root root;
        std::uint64_t seq = 0;
        QByteArray file;
    };
    struct Set {
        std::uint32_t id = 0;
        QString link;
        Link parsed;
        Policy policy = Policy::Browse;
        QString title;
        QString dir;
        bool dirByUser = false;
        QSet<QString> skipped;
        /// the user's file types; nullopt: the author's or the default
        std::optional<QStringList> exts;
        /// members decided already: path → root hex (a new path or root is decided once)
        std::map<QString, QString> known;
        std::optional<Version> applied;
        std::optional<Version> pending;
        /// inner manifests by root; mounts: path → the mounted version's root
        std::map<::ed3k::Root, QByteArray> inner;
        std::map<QString, ::ed3k::Root> mounts;
        /// mounts' new versions waiting for the user (Policy::Browse): path → root
        std::map<QString, ::ed3k::Root> pendingMounts;
        /// members added paused, waiting for their turn (one download per set at a time; only
        /// from a sets.json of before now: members of one source take turns in Ed3kJoinBase)
        std::vector<::ed3k::Root> queued;
        std::vector<Part> parts;
        std::optional<::ed3k::Topic> topic;
        QString error;
        /// the key it is followed under (hops.md §1), chosen at follow()
        ::ed3k::KeyKind key = ::ed3k::KeyKind::Node;
        /// in the add dialog: not saved, not listed, no news told
        bool draft = false;
        /// taken in the add dialog: members not seen then are chosen too
        bool whole = false;
        /// pinned here from a file or a search row, not by its author's link
        bool fromFile = false;
        bool startPaused = false;   ///< taken paused before its list of files was here
        qint64 takenAt = 0;         ///< unix s
        bool fetching = false;    ///< fileOnly: its manifest is on the way
        int category = 0;
        int priority = 1;
        mutable std::optional<Wanted> wanted;
        /// path → its file is here whole, as last read from disk (fileHere)
        mutable std::map<QString, bool> here;
        mutable qint64 hereAt = 0;
    };

    // was: void onEventPolled(const ::ed3k::Event& event, bool* handled);
    void onEventPolled(const ::ed3k::Event& event, ::ed3k::KeyKind key, bool* handled);
    /// hiding started / stopped: the sets of the anonymous key followed / dropped
    void onHideChanged(bool hiding);
    void onSessionStatus();
    /// keys of a paid scope: a hidden paid set without a version is followed again
    void onPaidKeys(const ::ed3k::Scope& scope);
    /// the paid scope of @p s (kind 3 of a `paid=1` link, kind 2 of a catalogue with an offer)
    [[nodiscard]] std::optional<::ed3k::Scope> paidScopeOf(const Set& s) const;
    /// tells Ed3kPaid of a paid set (its scope and offer)
    void followPaid(const Set& s);
    /// The sealed members of the applied version that are here sealed and not plain: opened,
    /// or the keys asked for (subscription.md §8.1, hidden-set.md §4.2).
    void openSealed(Set& s);
    /// false: not now (no key yet: asked for; opened already)
    bool openMember(Set& s, const Ed3kSetEntry& m, const QString& sealedPath, const QString& local);
    /// #12: the opened sealed members of the applied version into plainCopies()
    void notePlainCopies(const Set& s);
    /// <set dir>/.sealed/<wire name> (hidden-set.md §4.3); empty: none
    [[nodiscard]] QString sealedPathOf(const Set& s, const Ed3kSetEntry& m) const;
    [[nodiscard]] ListState listStateOf(const Set& s) const;
    void attach();
    bool followOnEngine(Set& s);
    // was: Set* setOfTopic(const ::ed3k::Topic& topic, QString* mountPath = nullptr);
    /// the set of @p topic followed under @p key
    Set* setOfTopic(const ::ed3k::Topic& topic, ::ed3k::KeyKind key, QString* mountPath = nullptr);
    /// setUnfollow under the set's key
    void unfollowOnEngine(Set& s);
    Set* find(std::uint32_t id);
    const Set* find(std::uint32_t id) const;
    void onManifest(Set& s, const ::ed3k::Root& root, const ::ed3k::Bytes& file, std::uint64_t seq);
    void onMountManifest(Set& s, const QString& path, const ::ed3k::Root& root, const ::ed3k::Bytes& file);
    void onInner(Set& s, const ::ed3k::Root& root, const ::ed3k::Bytes& file);
    void onMember(Set& s, const ::ed3k::event::SetMember& m);
    /// Downloads every wanted member of the applied version that is not here or on its way.
    void download(Set& s, bool paused = false);
    void apply(Set& s, bool paused);
    /// The set @p link names when followed already.
    Set* sameAs(const Link& link, const QString& text);
    Set& addSet(const Link& link, const QString& text);
    /// The manifest of a fileOnly set is here: checked, pinned when it has an author.
    void onManifestFile(Set& s, const QByteArray& file);
    void fetchManifest(Set& s);
    /// fileOnly: the inner sets not held yet
    void fetchInner(Set& s);
    /// Chosen files at a second path: copied from the first on a worker.
    void copyTwins(const Set& s, const std::optional<::ed3k::Root>& of = std::nullopt);
    [[nodiscard]] const Wanted& wantedOf(const Set& s) const;
    /// Whether @p local is there with @p size; read at most every kHereMs.
    [[nodiscard]] bool fileHere(const Set& s, const QString& path, const QString& local, std::uint64_t size) const;
    /// The kept manifest @p root goes, unless another set has it.
    void dropManifest(const Set& s, const ::ed3k::Root& root) const;
    /// A member's download at @p local, started (was: queued paused); false: none needed or refused.
    bool addMember(Set& s, const ::ed3k::Root& root, std::uint64_t size, const QString& local, const QByteArray& md4 = {}, bool paused = false);
    /// The next queued member of @p s when none of its downloads runs.
    void pumpQueue(Set& s);
    void pumpOwnerOf(const ::ed3k::Root& root);
    /// A download owned by a set not followed here (a .met copied in): a plain download.
    void releaseOrphan(const ::ed3k::Root& root);
    /// The files of a version, inner sets and mounts flattened (depth-limited).
    [[nodiscard]] std::vector<Ed3kSetEntry> flatten(const Set& s, const QByteArray& file) const;
    /// What one flatten() may still open (file-set.md §2.5: the rest stays unopened). A set
    /// named in many places is listed at each: without it the list grows by a power per level.
    struct FlattenBudget {
        std::size_t entries = 1'000'000;
        std::size_t bytes = 256U << 20;   ///< manifests parsed
    };
    void flattenInto(const Set& s, const QByteArray& file, const QString& prefix, int depth, FlattenBudget& budget,
                     std::vector<Ed3kSetEntry>& out) const;
    [[nodiscard]] Info infoOf(const Set& s) const;
    [[nodiscard]] QString setDir(const Set& s) const;
    [[nodiscard]] static std::optional<Link> parseLink(const QString& link);
    /// The filter in use: the user's, the author's (§5.3), else the default.
    [[nodiscard]] QStringList filterOf(const Set& s) const;
    /// FileSet.exts of the version shown
    [[nodiscard]] QStringList authorExtsOf(const Set& s) const;
    /// The members of the version shown not decided yet: Browse leaves them out, Download
    /// takes those of the filter.
    void decideNew(Set& s);
    /// Every member chosen by the filter again; those here or downloading stay chosen.
    void chooseByFilter(Set& s);
    /// The members of the version shown (pending, else applied), mounts' pending in place.
    [[nodiscard]] std::vector<Ed3kSetEntry> shownMembers(const Set& s) const;
    void markChanged(int delayMs = 300);
    void load();
    void save() const;
    void storeManifest(const ::ed3k::Root& root, const QByteArray& file) const;
    [[nodiscard]] QByteArray loadManifest(const ::ed3k::Root& root) const;
    [[nodiscard]] QString setsDir() const;

    Ed3kSession& m_session;
    Ed3kDownloads& m_downloads;
    QString m_configDir;
    QString m_incomingDir;
    std::map<std::uint32_t, Set> m_sets;
    std::uint32_t m_nextId = 1;
    /// mounted topics → (set id, path)
    std::map<::ed3k::Topic, std::pair<std::uint32_t, QString>> m_mountTopics;
    /// Topics whose last head check had nothing newer, whoever asked: a website (Ed3kNames)
    /// shares the engine's follow, a set taken after it gets no check of its own for hours.
    std::set<std::pair<::ed3k::KeyKind, ::ed3k::Topic>> m_checkedHeads;
    FollowUser m_followUser;
    std::unique_ptr<Ed3kManifestFiles> m_files;
    bool m_attached = false;
    bool m_changePending = false;
    Ed3kPaid* m_paid = nullptr;
    std::unique_ptr<Ed3kSealedOpener> m_opener;
    std::unique_ptr<Ed3kPlainCopies> m_plain;
    /// paid scopes whose keys were asked for since the last keys came
    std::set<::ed3k::Scope> m_keysAsked;
};

} // namespace eMule::ed3k
