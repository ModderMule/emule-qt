#pragma once

/// @file Ed3kEd2kJoin.h
/// @brief eD2K compat (ed3k Protocol.md §14.2, §14.4): eD2K downloads fed from ed3k too.
///
/// Every running eD2K part file looks up its ed3k root by the `ed2k` ALIAS (md4 ‖ size,
/// alias.md), downloads the blocks it misses into the part file (verified under BLAKE3 by
/// the engine) and serves the pieces it holds verified. eD2K sources with a derived user
/// hash are dialled over ed3k first (hint, port rule §14.1); eD2K is the fallback.
///
/// Pair trust (§14.4): a (root, ed2k) pair is trusted once a part holding ed3k bytes passes
/// its MD4 hash. A part failing MD4 whose blocks pass under the root (aliasSearchPartFailed),
/// or a FileStatus naming another ed2k hash, makes the pair false: the root is dropped (no
/// peer blamed) and the next candidate tried.
///
/// A guessed root (Ed3kCandidates: same size, like name; no ALIAS): the same pair trust, but
/// until it is trusted only kCandidateParts parts take its bytes, and the first one failing
/// MD4 makes it false, whatever else the part held. The eD2K hash of the download always wins.
///
/// An ed3k file whose eD2K hash is known (search row, link: FileInfo's `ed2k`) is added here as
/// one eD2K download (addDownload): eD2K sources from servers/Kad, ed3k ones by its root, tried
/// at once (pair Unknown, trusted as an ALIAS-found one).
///
/// The root in use (addDownload's, ALIAS-found, trusted guess) is kept in ed2k/roots.tsv until
/// the download completes, is removed or the pair turns false: a restart takes it again, no
/// alias search (none may publish an `ed2k` ALIAS for it).

#include "Ed3kJoinBase.h"

#include "app/AppContext.h"
#include "client/ClientStateDefs.h"

#include <QByteArray>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <algorithm>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace eMule {
class DownloadQueue;
class PartFile;
class UpDownClient;
} // namespace eMule

namespace eMule::ed3k {

class Ed3kEd2kJoin : public Ed3kJoinBase {
    Q_OBJECT

public:
    enum class Pair : std::uint8_t { Unknown, Trusted, False };
    Q_ENUM(Pair)

    Ed3kEd2kJoin(Ed3kSession& session, DownloadQueue& queue, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kEd2kJoin() override;

    void start() override;
    void stop() override;
    /// Pref ed3kJointDownloads; off: stopped (clients fall back to eD2K).
    void setEnabled(bool on);
    [[nodiscard]] bool isEnabled() const { return m_enabled; }
    /// A root another download of this node holds (plain ed3k downloads): not opened here.
    void setRootTaken(std::function<bool(const ffi::Root&)> taken) { m_rootTaken = std::move(taken); }
    /// Parts of an md4 another (unproven) candidate tests or wrote into: a root guess keeps out.
    void setPartsTaken(std::function<std::set<std::uint32_t>(const QByteArray&)> taken) { m_partsTaken = std::move(taken); }

    /// An ed3k file of known eD2K hash as one eD2K download fed from both networks (§14.4),
    /// @p root used at once. false: not for here (join off, eD2K off, hiding, declined, a plain
    /// ed3k download of the root): the caller adds a plain ed3k download. Error: refused.
    std::expected<bool, QString> addDownload(const ffi::Root& root, const QByteArray& md4, std::uint64_t size,
                                             const QString& name, int category, bool paused);
    /// The root addDownload seeded or a former run used for @p md4, not taken yet (the download
    /// paused, join stopped).
    [[nodiscard]] std::optional<ffi::Root> seededRoot(const QByteArray& md4) const;

    /// AppContext::ed3kHint: a download source about to be asked (§14.2).
    AppContext::Ed3kHint offerHint(UpDownClient& client, bool wait);
    /// AppContext::partVerdict, queued by the daemon: eD2K part @p part of @p md4.
    void onPartVerdict(const QByteArray& md4, std::uint32_t part, bool ok);

    /// The root in use for @p md4; nullopt: none (yet).
    [[nodiscard]] std::optional<ffi::Root> rootOf(const QByteArray& md4) const;
    [[nodiscard]] Pair pairOf(const QByteArray& md4) const;
    /// Bytes written into the part file from ed3k.
    [[nodiscard]] std::uint64_t ed3kBytes(const QByteArray& md4) const;
    /// Parts an untrusted root guess of @p md4 may fill (no other candidate's, #320); empty: none.
    [[nodiscard]] std::set<std::uint32_t> candidatePartsOf(const QByteArray& md4) const;
    /// What File Details shows for a tracked file.
    struct FileInfo {
        std::optional<ffi::Root> root;
        Pair pair = Pair::Unknown;
        bool searching = false;   ///< alias search running, no root yet
        std::uint64_t bytes = 0;
        int sources = 0;          ///< ed3k streams of the root
        int transferring = 0;     ///< of them holding a slot
        int a4af = 0;             ///< peers serving another file first (§12.5)
        std::uint64_t size = 0;   ///< size of the ed2k alias (md4 ‖ size) looked up
        /// ed3k streams holding each eD2K part (every 4 MiB piece it spans); empty: no FileStatus yet
        std::vector<std::uint16_t> partSources;
    };
    /// nullopt: not tracked (paused, stopped, complete, join off).
    [[nodiscard]] std::optional<FileInfo> infoOf(const QByteArray& md4) const;
    // -- guessed roots (Ed3kCandidates) ----------------------------------------

    /// Parts a guessed root may fill before it is trusted.
    static constexpr std::size_t kCandidateParts = 2;
    /// No root, no alias search running: a guess may be tried (alias.md comes first).
    [[nodiscard]] bool wantsCandidate(const QByteArray& md4) const;
    /// Tries @p root for @p md4 (its size is the file's). false: not wanted, refused, taken.
    bool offerCandidate(const QByteArray& md4, const ffi::Root& root);
    /// The guess in use (trusted ones too); nullopt: none, or the root came from an ALIAS.
    [[nodiscard]] std::optional<ffi::Root> candidateOf(const QByteArray& md4) const;
    /// Gives the guess up without a verdict (nothing came); its bytes in open parts go.
    void withdrawCandidate(const QByteArray& md4);
    /// Every untrusted guess (pref off, hiding); trusted pairs stay.
    void withdrawCandidates();
    /// A trusted guess with this share of the file verified under both hashes: its `ed2k` ALIAS
    /// record goes out, the file not complete yet (alias.md §3). 0 = not before it is complete.
    void setCandidateAliasPercent(int percent) { m_aliasPercent = std::clamp(percent, 0, 100); }
    /// Bytes of @p md4 verified under both hashes (trusted guesses only).
    [[nodiscard]] std::uint64_t provenBytes(const QByteArray& md4) const;
    /// That record is out.
    [[nodiscard]] bool candidateAliasOut(const QByteArray& md4) const;

    /// Gap between alias searches of a file not found (tests shorten it).
    void setSearchGap(int ms) { m_searchGapMs = ms; }
    /// How long an eD2K dial waits for the ed3k answer of a hinted source.
    void setHintTimeout(int ms) { m_hintTimeoutMs = ms; }
    /// Files of the queue taken / dropped, searches and hints due (also on a timer). A file
    /// whose size is in doubt (PartFile::isSizeContradicted) is dropped; one whose size was
    /// corrected is looked up again under the new md4 ‖ size.
    void sync();

signals:
    void pairChanged(const QByteArray& md4, eMule::ed3k::Ed3kEd2kJoin::Pair pair);
    /// A guessed root is another file: dropped, never tried again.
    void candidateFalse(const QByteArray& md4, const ::ed3k::Root& root);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    [[nodiscard]] QString downloadName(const ffi::Root& root, const Download& d) const override;
    void onFileBlock(const Download& d, const ffi::event::Block& b) override;
    void onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data) override;
    void onDownloadHashes(const Download& d, const ffi::Bytes& blob) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    void onOtherEvent(const ffi::Event& event) override;
    void onStreamOpened(const ffi::Root& root, std::uint64_t stream, const ffi::Source& source) override;
    void onStreamStatus(const ffi::event::FileStatus& status) override;
    void onStreamClosed(const ffi::event::StreamClosed& closed) override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;

private:
    /// A hinted eD2K source: dialled over ed3k (source.hint), its client told the outcome.
    struct Hint {
        ffi::Source source;
        QPointer<UpDownClient> client;
        qint64 deadline = 0;
        std::uint64_t stream = 0;
        bool told = false;      ///< client got Failed / Untried already (eD2K goes on)
        bool answered = false;  ///< usable FileStatus came: Preferred
    };
    struct File {
        QByteArray md4;
        std::uint64_t size = 0;
        QString name;
        std::optional<ffi::Root> root;
        std::optional<std::uint32_t> search;  ///< alias search in use (open while the root is used)
        bool searching = false;        ///< no AliasFound yet
        qint64 nextSearch = 0;
        std::set<ffi::Root> refused;   ///< false pairs and taken roots
        Pair pair = Pair::Unknown;
        std::set<std::uint64_t> blocks;  ///< blocks with bytes from ed3k
        std::set<std::uint64_t> whole;   ///< blocks written whole from ed3k (servable)
        std::uint64_t bytes = 0;
        ffi::Bytes hashes;
        bool shareDirty = false;
        bool candidate = false;          ///< the root is a guess
        std::set<std::uint32_t> candidateParts;   ///< parts an untrusted guess may fill
        std::set<std::uint32_t> candidateWrote;   ///< parts with its bytes: a border block is not always in both
        int candidateFails = 0;          ///< mixed parts failed after it was trusted
        std::set<std::uint64_t> proven;  ///< guess: blocks verified under both hashes
        bool proving = false;            ///< a worker checks blocks
        std::vector<Hint> hints;
    };

    void onTick();
    /// A new download, alone: the rest of sync() waits for the tick (thousands may be added).
    void onAdded(PartFile& pf);
    /// Alias searches without an answer yet.
    [[nodiscard]] int runningSearches() const;
    [[nodiscard]] PartFile* partFile(const QByteArray& md4) const;
    [[nodiscard]] static bool eligible(const PartFile* f);
    [[nodiscard]] static QString ownerOf(const QByteArray& md4) { return QString::fromLatin1(md4.toHex()); }
    [[nodiscard]] File* fileOfOwner(const QString& owner);
    [[nodiscard]] const File* fileOfOwner(const QString& owner) const;
    [[nodiscard]] File* fileOfRoot(const ffi::Root& root);
    File* ensureFile(PartFile& f);
    void forget(const QByteArray& md4);
    void startSearch(File& f);
    void onAliasFound(const ffi::event::AliasFound& found);
    /// The next candidate of the file's search; none: search ended, hints told.
    void takeNextCandidate(File& f);
    void openRoot(File& f);
    /// Stops using the root; @p falsePair: never again for this file.
    void dropRoot(File& f, bool falsePair, const QString& why);
    void setPair(File& f, Pair pair);
    /// The parts an untrusted guess may fill: empty ones first.
    void pickCandidateParts(File& f, const PartFile& pf);
    /// The block at @p off has missing bytes in the parts of an untrusted guess.
    [[nodiscard]] bool candidateMisses(const File& f, const PartFile& pf, std::uint64_t off) const;
    /// Gaps again where an unproven guess wrote: parts that did not pass MD4.
    void dropUnproven(const File& f);
    /// onPartVerdict for a guess, its blocks of the part in @p whole.
    void judgeCandidate(File& f, std::uint32_t part, bool pure);
    /// A trusted guess: blocks of MD4 verified parts checked under the root (its block values),
    /// for setCandidateAliasPercent. One that fails makes the pair false (§14.4).
    void proveMore(File& f);
    /// The client may go on over eD2K (Untried: ed3k asked again later; Failed: never).
    void releaseHint(Hint& h, Ed3kRoute route);
    void releaseHints(File& f);
    void shareVerified(File& f);
    /// roots.tsv: md4 → root kept over a restart
    void loadSavedRoots();
    void saveRoot(const QByteArray& md4, const ffi::Root& root);
    void unsaveRoot(const QByteArray& md4);
    /// One write for all changes until it fires: the file is written whole.
    void writeSavedRootsLater();
    void writeSavedRoots();
    [[nodiscard]] QString savedRootsPath() const;
    [[nodiscard]] bool blockServable(const File& f, const PartFile& pf, std::uint64_t off) const;
    [[nodiscard]] std::uint64_t blockEnd(const File& f, std::uint64_t off) const;

    DownloadQueue& m_queue;
    bool m_enabled = true;
    std::function<bool(const ffi::Root&)> m_rootTaken;
    std::function<std::set<std::uint32_t>(const QByteArray&)> m_partsTaken;
    std::map<QByteArray, File> m_files;
    /// addDownload: md4 → root, taken when the file is tracked (ensureFile)
    std::map<QByteArray, ffi::Root> m_seeded;
    /// roots in use, kept over a restart (roots.tsv)
    std::map<QByteArray, ffi::Root> m_saved;
    std::map<std::uint32_t, QByteArray> m_searches;
    QTimer m_tick;
    QTimer m_rootsSave;   // active = m_saved is newer than roots.tsv
    int m_aliasPercent = 0;
    int m_searchGapMs = 60 * 60 * 1000;
    int m_hintTimeoutMs = 30 * 1000;
    static constexpr int kMaxSearches = 4;
    static constexpr std::size_t kMaxWanted = 128;
};

} // namespace eMule::ed3k
