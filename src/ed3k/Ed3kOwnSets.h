#pragma once

/// @file Ed3kOwnSets.h
/// @brief The user's own ed3k sets ("My ed3k Sets", file-set.md §1-§5, hidden-set.md,
/// subscription.md §8): a folder or a list of files published as a set that changes, signed
/// by a key of its own.
///
/// - Kinds: open (an ordinary signed set, `ed3k:set?key&id`), hidden (hidden-set.md: the link
///   with `s` is a credential, never logged; members sealed with its k_data, §4.2), paid (a
///   catalogue, subscription.md §8.2: the offer of Ed3kPaidSeller in FileSet.offer, every
///   member sealed with the k_data of the epoch it is published in, §8.1).
/// - A version: members hashed on a worker (hashInBackground), sealed ones sealed first
///   (Ed3kSealedSealer, a random 12-byte nonce each) into <set dir>/.sealed/<wire name>
///   (hidden-set.md §4.3), the manifest written (setManifestWrite: checked as a reader checks
///   it), shared (shareBlob) and published (setPublish with the set key; hidden:
///   hiddenSealManifest → setPublishHidden). Open members: SOURCE and keywords; sealed members
///   and a hidden manifest: SOURCE only, named by their wire name (packmule publishes no MEMBER
///   record for them).
/// - A member carried into a later version keeps its root (and epoch, its sealed file: §8.1
///   "not resealed") while its file is unchanged (size, modification time).
/// - New version (seq + 1): on request (publishNewVersion, retitle), a sold set's newer offer
///   (a stop, new terms, a new season). At start every published set is shared and published
///   again: the version kept when nothing changed (its head re-signed), else a new one.
/// - unpublish(): ed3k_set_unpublish (no keywords, MEMBER records nor 24 h head any more), the
///   files no longer shared; the set stays listed, "Publish New Version" brings it back.
/// - Key (hops.md §1): a set is under the key of its member files (Ed3kHide::keyOf); files of
///   neither key take the set's, a new set's is Ed3kHide::keyForUse(). Members under both
///   keys, or under the other key than the set's, are refused (no version); for the latter the
///   set is offered under the files' key (offerKey, shareUnderKey). State from the core's set
///   calls is the same refusal. Manifest, members and records go under the set's key; one of
///   the anonymous key is published only while hiding runs.
/// - Persisted: Config/ed3k/own-sets.json (owner-only) and Config/ed3k/own-sets/: <id>.key
///   (the set key, a secret), <id>.secret (a hidden set's link secret), <id>.manifest (the
///   version published), <id>/.sealed/ (sealed members).
///
/// - Several authors (multi-author-set.md): rules of open parts in a set's manifest (setOpen,
///   §3.1), directories handed to another author's set followed here (addMount, §2: the version
///   Ed3kSets holds), co-owners (setCoOwners: the owner signs a grant naming its own key and
///   theirs, `required` 1; coOwnerInvite hands it out; joinCoOwner takes one with this node's
///   co-owner key; every co-owner then publishes alone, `seq` = max(seq + 1, Unix time) so none
///   falls behind), parts of another's open set (Kind::Part, §3.3: a key of its own per part,
///   a certificate of an issuer pasted in, setPartPublish), and certificates issued with this
///   node's issuer key (issueCert, §3.2).
///
/// ToDo: kind 3 of subscription.md §2 (a paid hidden set, `paid=1`) is not offered.
/// ToDo: co-owners with `required` above 1 in the GUI (packmule has it: setManifestWriteJoint
/// gives a draft, setManifestCosign / setJointStatus; the draft and head cosignatures go
/// between the co-owners outside ed3k, §1.2, §1.3).
/// - was: ToDo: a part under the anonymous key (no anonymous twin of setPartPublish yet).
///   (done: a part and a co-owned set publish under either key, setPartPublish /
///   setPublishJoint with the set's key)
/// - A fixed set (the GUI's "ed3k Folder", as a torrent): one version for good. Its link pins it
///   (`b3`, `sz`), no folder watch, no new version; a file that changed or is gone is no longer
///   shared, the manifest stays. fileOf(): the manifest to save as .ed3kset.
/// - Open members carry their eD2K hash (Member.ed2k), never in a set of the anonymous key.
/// - Posts from websites (name.md §6.6): postAuthor() says what a post would be published as,
///   post() writes the posted files into the part's folder (a new part: own-sets/posts/<part
///   id>, its own key) and publishes a new version.
/// - was: ToDo: members are not watched: a changed folder needs "Publish New Version" (or a
///   restart) (done: setWatchFolders, pref ed3kOwnSetsWatch: the folders of published sets and
///   their subfolders on a SharedDirWatcher; a change whose scan differs publishes a new version).

#include "Ed3kJoinBase.h"
#include "Ed3kPaidSeller.h"
#include "Ed3kStore.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QJsonValueRef>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace eMule {
class SharedDirWatcher;
}

namespace eMule::ed3k {

class Ed3kSession;
class Ed3kSealedSealer;

class Ed3kOwnSets : public Ed3kJoinBase {
    Q_OBJECT

public:
    /// IPC kinds (1145-1147); Part: this node's part of another's open set (multi-author-set.md §3.3)
    enum class Kind : int { Open = 1, Hidden = 2, Paid = 3, Part = 4 };

    /// The rules of open parts (multi-author-set.md §3.1).
    struct IssuerRule {
        ::ed3k::Key32 key{};
        QString name;
        std::uint64_t maxSize = 0;   ///< 0: the caps alone
        std::uint32_t maxFiles = 0;
    };
    struct AuthorRule {
        QByteArray author;           ///< node ID, 16 bytes
        bool banned = false;
        std::uint64_t below = 0;
        std::uint64_t maxSize = 0;   ///< 0: no change
        std::uint32_t maxFiles = 0;
    };
    struct OpenRules {
        QString dir;
        std::uint64_t maxSize = 0;
        std::uint32_t maxFiles = 0;
        std::vector<IssuerRule> issuers;
        std::vector<AuthorRule> changes;
    };
    /// A directory handed to another author's set (multi-author-set.md §2).
    struct MountRule {
        QString path;                ///< in the set
        ::ed3k::Key32 key{};
        QByteArray id;
        std::uint64_t maxSize = 0;   ///< 0: no limit
        std::uint32_t maxFiles = 0;
    };
    /// The version of a followed set a mount names: its manifest, files and their size.
    struct HeldVersion {
        ::ed3k::Root root;
        std::uint64_t size = 0;
        std::uint32_t files = 0;
        std::uint64_t total = 0;
    };

    /// A set as the GUI lists it. `link` is empty for a hidden set (a credential: linkOf()).
    struct Info {
        QString id;               ///< FileSet.id, 32 hex digits
        QString title;
        QString folder;           ///< empty: a list of files
        int files = 0;
        std::uint64_t size = 0;   ///< of the members' plain files
        std::uint64_t seq = 0;    ///< the version published; 0: none yet
        Kind kind = Kind::Open;
        bool published = false;
        bool building = false;    ///< a version is being made
        bool fixed = false;       ///< one version for good; `link` pins it ("" until published)
        QString scope;            ///< hex of a paid set's scope; empty: not sold
        bool sold = false;        ///< sold now (not stopped)
        bool stopped = false;
        QString link;             ///< open only
        QString error;            ///< of the last version made, localized
        /// "Node" / "Anonymous" (Ed3kHide::keyName); empty: none chosen yet
        QString key;
        /// a version was refused for files under this key: the set may move there (shareUnderKey)
        QString offerKey;
        /// file types suggested to followers (file-set.md §5.3 `exts`)
        QStringList exts;
        std::optional<OpenRules> open;
        std::vector<MountRule> mounts;
        /// co-owners (base32 keys, this node's first); empty: one author
        QStringList coOwners;
        bool coOwned = false;      ///< joined as a co-owner: another's set
        /// Part: the set it belongs to (its link), its author key (base32), the certified name
        QString partOf;
        QString authorKey;
        QString certName;
    };

    /// @p configDir: Config/ (ed3k/own-sets.json and ed3k/own-sets/ below it), loaded here.
    Ed3kOwnSets(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kOwnSets() override;

    void start() override;
    void stop() override;

    /// Paid sets are sold there (null: none can be sold).
    void setSeller(Ed3kPaidSeller* seller);
    /// Watches the folders of published sets (and their subfolders) while the node runs: a
    /// change that alters the members publishes a new version (as publishNewVersion).
    void setWatchFolders(bool on);
    [[nodiscard]] bool watchesFolders() const { return m_watch; }
    /// The watcher's quiet time and longest hold (tests shorten them).
    void setWatchTimings(int settleMs, int maxHoldMs);
    /// The directories watched now (tests).
    [[nodiscard]] QStringList watchedDirs() const;
    /// Roots Shared Files or the downloads hold (shareUnderKey: not moved from there).
    void setHeldElsewhere(std::function<bool(const ::ed3k::Root&)> f) { m_heldElsewhere = std::move(f); }

    /// A new set of @p folder (every file below it) or @p files, published at once (a paid
    /// one once sold: sell()). The id. The error is user-visible.
    /// @p exts: file types suggested to followers (§5.3), normalised here.
    /// @p fixed (open sets only): one version for good, see the header.
    std::expected<QString, QString> create(const QString& title, const QString& folder, const QStringList& files, Kind kind,
                                           const QStringList& exts = {}, bool fixed = false);
    /// The manifest of a published open set (what a `.ed3kset` file holds): file name, bytes.
    [[nodiscard]] std::expected<std::pair<QString, QByteArray>, QString> fileOf(const QString& id) const;
    /// A part of the open set of @p setLink (Kind::Part, multi-author-set.md §3.3) with a key of
    /// its own; @p cert: an issuer's certificate for that key (certText; empty: none, later
    /// with setPartCert). Published at once.
    std::expected<QString, QString> createPart(const QString& setLink, const QString& title, const QString& folder,
                                               const QStringList& files, const QString& cert = {});
    /// A certificate pasted in for a part (empty: none); a published part gets a new version.
    std::expected<void, QString> setPartCert(const QString& id, const QString& cert);
    /// The rules of open parts (nullopt: none); a published set gets a new version.
    std::expected<void, QString> setOpen(const QString& id, const std::optional<OpenRules>& rules);
    /// A directory handed to the set of @p setLink, followed here (heldVersion names its version).
    std::expected<void, QString> addMount(const QString& id, const QString& path, const QString& setLink, std::uint64_t maxSize,
                                          std::uint32_t maxFiles);
    std::expected<void, QString> removeMount(const QString& id, const QString& path);
    /// Where mounts find the version of a followed set (Ed3kSets).
    void setHeldVersion(std::function<std::optional<HeldVersion>(const ::ed3k::Key32&, const QByteArray&)> f) { m_heldVersion = std::move(f); }
    /// Co-owners of a set of this node's own (base32 keys of others; empty: one author again):
    /// a new grant (number + 1, this node's key first, required 1), then a new version.
    std::expected<void, QString> setCoOwners(const QString& id, const QStringList& keys);
    /// The grant of a co-owned set as text to hand to the co-owners (`ed3kgrant:…`).
    [[nodiscard]] std::expected<QString, QString> coOwnerInvite(const QString& id) const;
    /// Joins another's set as a co-owner with @p invite (coOwnerInvite of its owner, naming
    /// coOwnerKey()): a set of this node publishing @p folder / @p files under the grant.
    std::expected<QString, QString> joinCoOwner(const QString& invite, const QString& title, const QString& folder, const QStringList& files);
    /// This node's co-owner key (base32): what an owner adds with setCoOwners. Made once.
    [[nodiscard]] QString coOwnerKey();
    /// This node's issuer key (base32): what a set's rules name as issuer. Made once.
    [[nodiscard]] QString issuerKey();
    /// A certificate of this node's issuer key for @p authorKey (base32 or hex) and @p name,
    /// valid @p days (0: no end), as text to hand to the author (`ed3kcert:…`).
    std::expected<QString, QString> issueCert(const QString& authorKey, const QString& name, int days);
    /// What a post from a website of the set (@p owner, @p setId) would be published as
    /// (name.md §6.6): this node's part of it, if any.
    struct PostAuthor {
        bool canPost = true;          ///< false: @c why (a part of a list of files, not running)
        QString why;
        QString partId{};             ///< empty: none yet, made at the first post
        std::optional<::ed3k::Key32> key{};    ///< the part's author key
        QString keyText{};                     ///< it in base32
        std::optional<::ed3k::Key32> issuer{}; ///< of its certificate (valid now)
        QString certName{};
        std::uint64_t nextSeq = 1;
        std::map<QString, std::uint64_t> files{}; ///< path → size of the version held
    };
    [[nodiscard]] PostAuthor postAuthor(const ::ed3k::Key32& owner, const QByteArray& setId) const;
    /// The user said yes to a post (§6.6): @p files (path in the part, data) written into the
    /// part's folder (a posted path replacing the file there), a new version published; no part
    /// yet: one made in own-sets/posts/<hex> titled @p title. The part's id.
    std::expected<QString, QString> post(const ::ed3k::Key32& owner, const QByteArray& setId, const QString& title,
                                         const std::vector<std::pair<QString, QByteArray>>& files);
    /// A new version: the folder scanned again (or the files), seq + 1. A set unpublished is
    /// published again.
    std::expected<void, QString> publishNewVersion(const QString& id);
    std::expected<void, QString> retitle(const QString& id, const QString& title);
    /// The file types suggested to followers (§5.3); a published set gets a new version.
    std::expected<void, QString> setExts(const QString& id, const QStringList& exts);
    /// Stops publishing (ed3k_set_unpublish) and sharing the files; the set stays listed.
    std::expected<void, QString> unpublish(const QString& id);
    /// Sells the set (Ed3kPaidSeller, kind 2, its key the publisher) with @p terms; a set sold
    /// already: new terms. Its members are sealed in the next version. The scope.
    std::expected<QString, QString> sell(const QString& id, const Ed3kPaidSeller::Terms& terms);
    /// The user agreed to share the set under @p key (hops.md §1, the key its files are under):
    /// taken back under the old key, its files moved along, a new version under @p key. A file
    /// of the other key held elsewhere (Shared Files, downloads, another own set) refuses it.
    std::expected<void, QString> shareUnderKey(const QString& id, ::ed3k::KeyKind key);

    [[nodiscard]] bool has(const QString& id) const;
    [[nodiscard]] std::vector<Info> list() const;
    [[nodiscard]] std::optional<Info> info(const QString& id) const;
    /// The set's link; a hidden set's carries `s` (a credential: never log it). Empty: none.
    [[nodiscard]] QString linkOf(const QString& id) const;
    /// The head target of a published open or paid set (tests).
    [[nodiscard]] std::optional<::ed3k::Topic> headOf(const QString& id) const;
    /// The manifest root of the version published (sealed for a hidden set).
    [[nodiscard]] std::optional<::ed3k::Root> manifestOf(const QString& id) const;
    [[nodiscard]] QString statePath() const;
    /// Config/ed3k/own-sets/<id>: the set's own files (.sealed/ below it).
    [[nodiscard]] QString setDir(const QString& id) const;

signals:
    /// The list, a version or a sale state changed; coalesced.
    void changed();
    /// A version was published (@p ok) or failed (the error in info()).
    void versionDone(const QString& id, quint64 seq, bool ok);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    void onFileBlock(const Download& d, const ::ed3k::event::Block& b) override;
    void onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    [[nodiscard]] GoneCheck goneCheck(const Shared& s) const override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;
    /// members and manifests go under the set's key (hops.md §1)
    [[nodiscard]] bool anonCapable() const override { return true; }
    /// a set lists files of one key only: its files move with it (shareUnderKey), never alone
    [[nodiscard]] bool keepsKey(const ::ed3k::Root& root) const override;
    void onHideChanged(bool hiding) override;

private:
    struct Member {
        QString path;             ///< in the set, "/" between components
        QString file;             ///< the plain file here
        qint64 fileSize = -1;
        qint64 mtimeMs = -1;
        ::ed3k::Root root{};    ///< of the shared file (the sealed one when sealed)
        std::uint64_t size = 0;
        std::optional<std::uint64_t> epoch;   ///< paid: sealed with this epoch's key
        bool sealed = false;      ///< hidden: sealed with the link's k_data
        QString sealedPath;       ///< the sealed copy; empty: open
        QByteArray ed2k;          ///< eD2K hash (16 B) of an open member; empty: not hashed yet
    };
    struct Set {
        QByteArray id;
        QString title;
        QString folder;
        QStringList files;
        QStringList exts;         ///< FileSet.exts (§5.3)
        Kind kind = Kind::Open;
        std::uint64_t seq = 0;
        std::uint64_t created = 0;
        QString scope;            ///< hex, sold
        QByteArray offer;         ///< in the version published
        bool published = false;
        bool fixed = false;       ///< one version for good
        /// fixed: the version's manifest, what the link pins
        std::optional<::ed3k::Root> pin;
        std::uint64_t pinSize = 0;
        std::vector<Member> members;
        std::optional<::ed3k::Root> manifest;   ///< shared now (sealed for hidden)
        std::optional<::ed3k::Topic> head;
        QString error;
        /// the key it is published under (hops.md §1); nullopt: none chosen yet
        std::optional<::ed3k::KeyKind> key;
        /// offered after a refusal: the key its files are under (not kept)
        std::optional<::ed3k::KeyKind> offerKey;
        std::optional<OpenRules> open;
        std::vector<MountRule> mounts;
        /// a serialised SignedGrant: versions are joint, cosigned by this node's key in it
        QByteArray grant;
        /// Part: the set (owner key, FileSet.id) and a certificate (serialised Cert)
        std::optional<::ed3k::Key32> partOwner;
        QByteArray partSetId;
        QByteArray cert;
        /// rules, mounts, co-owners or a certificate changed: the next version is a new one
        bool newVersionDue = false;
    };
    struct Build;

    void onSellerChanged();
    void checkOffers();
    /// A file of a set as scanned: path in the set, file, size, mtime
    struct ScannedFile {
        QString path;
        QString file;
        qint64 size = 0;
        qint64 mtimeMs = 0;
    };
    /// Starts a version of @p s: @p restore: the one kept when nothing changed. Its files are
    /// scanned on a worker first.
    void startBuild(Set& s, bool restore);
    /// The build of @p s (scanned) goes on with @p files.
    void buildFrom(Set& s, bool restore, std::vector<ScannedFile> files);
    void buildStep(const QString& owner);
    void buildFailed(const QString& owner, const QString& error);
    void finishBuild(const QString& owner);
    /// The manifest of @p b written, shared and published; false: @p error.
    bool publishVersion(Set& s, Build& b, QString* error);
    /// The members of @p b shared (open: SOURCE and keywords; sealed: SOURCE only).
    void shareMembers(Set& s, Build& b);
    /// The key of the version @p b (hops.md §1): that of its files; nullopt: refused, why in
    /// @p error, the key offered in s.offerKey.
    [[nodiscard]] std::optional<::ed3k::KeyKind> versionKey(Set& s, const Build& b, QString* error);
    /// "the files are under @p files, the set under @p set: share the set under @p files?"
    [[nodiscard]] static QString keyRefusal(::ed3k::KeyKind files, ::ed3k::KeyKind set);
    void unshareSet(Set& s);
    /// Why a fixed set is not altered; empty: it may be.
    [[nodiscard]] static QString fixedRefusal(const Set& s);
    /// The watcher follows the published folder sets (and their subfolders now); none while off.
    /// The subfolders are walked on a worker (was: here, on each folder event).
    void updateWatch();
    /// @p dir changed (empty: anything, an overflow): sets whose files changed get a version.
    /// Scanned on a worker; the versions start here when it is back.
    void onFolderChanged(const QString& dir);
    /// What a worker needs to tell whether a set's files changed.
    struct ScanJob {
        QString idHex;
        QString folder;
        QStringList files;
        std::vector<Member> members;   ///< of the last version or the one being built
    };
    /// The files of @p job differ from its members; any thread.
    [[nodiscard]] static bool filesChanged(const ScanJob& job);
    /// the files of @p s now: (path in the set, file)
    [[nodiscard]] std::vector<std::pair<QString, QString>> scan(const Set& s) const;
    /// scan() of a folder or a file list; any thread
    [[nodiscard]] static std::vector<std::pair<QString, QString>> scanFiles(const QString& folder, const QStringList& files);
    /// scanFiles() with each file's size and mtime; any thread
    [[nodiscard]] static std::vector<ScannedFile> statFiles(const QString& folder, const QStringList& files);
    /// @p folders and their subfolders, dot names left out; any thread
    [[nodiscard]] static QStringList watchDirsOf(const QStringList& folders);
    [[nodiscard]] std::optional<Seed> keyOf(const Set& s) const;
    /// The set's own key, public (a co-owned set: this node's key in the grant)
    [[nodiscard]] std::optional<::ed3k::Key32> publicKeyOf(const Set& s) const;
    /// This node's index in a co-owned set's grant
    [[nodiscard]] std::optional<std::uint32_t> signerIndex(const Set& s) const;
    /// The owner key a set's link names: the grant's owner, else its own key
    [[nodiscard]] std::optional<::ed3k::Key32> ownerKeyOf(const Set& s) const;
    /// The manifest of a new version @p f of @p s (joint, part, or sole); error localized
    [[nodiscard]] std::expected<QByteArray, QString> writeManifest(const Set& s, const Secret& key, const ::ed3k::SetFields& f,
                                                                    const std::vector<::ed3k::SetMemberIn>& in) const;
    /// Mounts and rules into @p f and @p in
    [[nodiscard]] std::expected<void, QString> addRules(const Set& s, ::ed3k::SetFields& f, std::vector<::ed3k::SetMemberIn>& in) const;
    /// a secret of this node in own-sets/ (co-owner, issuer key), made once
    [[nodiscard]] std::optional<Seed> nodeKey(const QString& file) const;
    [[nodiscard]] QString hiddenLink(const Set& s) const;
    [[nodiscard]] Info infoOf(const Set& s) const;
    [[nodiscard]] static QString ownerOf(const QByteArray& id);
    Set* find(const QString& id);
    const Set* find(const QString& id) const;
    Set* findOwner(const QString& owner);
    /// Serves @p path under @p root (sharedRead): a member file
    bool serveFile(const QString& owner, const ::ed3k::Root& root, std::uint64_t size, const QString& name, const QString& path,
                   std::span<const std::byte> hashes);
    void markChanged();
    /// the fields of multi-author-set.md in own-sets.json
    static void loadAuthors(Set& s, const QJsonObject& o);
    static void saveAuthors(const Set& s, QJsonValueRef out);
    void load();
    void save() const;
    [[nodiscard]] QString ownDir() const;

    std::map<QByteArray, Set> m_sets;
    std::map<QString, std::unique_ptr<Build>> m_builds;   ///< by owner
    /// shared member files: serve id → (path, size)
    std::map<int, std::pair<QString, std::uint64_t>> m_serve;
    std::map<::ed3k::Root, int> m_serveOf;
    int m_nextServe = 1;
    QPointer<Ed3kPaidSeller> m_seller;
    std::function<bool(const ::ed3k::Root&)> m_heldElsewhere;
    std::function<std::optional<HeldVersion>(const ::ed3k::Key32&, const QByteArray&)> m_heldVersion;
    std::unique_ptr<Ed3kSealedSealer> m_sealer;
    QTimer m_offerTimer;
    bool m_changePending = false;
    bool m_watch = false;
    int m_watchSettleMs = 2000;
    int m_watchMaxHoldMs = 10000;
    SharedDirWatcher* m_watcher = nullptr;
    quint64 m_watchGen = 0;   ///< a newer walk or a stop makes older ones stale
    quint64 m_scanGen = 0;    ///< of the last folder-event scan
    QHash<QString, quint64> m_scanOf;   ///< set id -> its newest scan out; older ones are stale
};

} // namespace eMule::ed3k
