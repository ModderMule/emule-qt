#pragma once

/// @file PowerShare.h
/// @brief PowerShare: requesters of chosen files are served ahead of the normal queue.
///
/// Idea: MorphXT (ZZ upload system). The lane itself is in UploadQueue (eD2K) and in packmule's
/// queue (ed3k, told by Ed3kShared); a file's mode and state are in KnownFile. This class runs the automatic mode: it switches files on and
/// off by complete sources and uploaded copies, and has the sources looked up.
/// Unlike MorphXT the sources are not only what our own requesters claim.

#include "files/AvailabilityLookup.h"
#include "transfer/PowerShareMode.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QObject>

#include <functional>
#include <memory>
#include <vector>

namespace eMule {

class KnownFile;
class SharedFileList;
class UploadQueue;

/// The ed3k side, which core does not link (ed3k::Ed3kPowerShare). Files by their
/// fileHash(), also ed3k-only ones.
struct PowerShareEd3k {
    struct Requester {
        QByteArray hash;
        bool waiting = false;   ///< else it holds a slot
        bool partial = false;   ///< holds some of the file
    };
    std::function<std::vector<Requester>()> requesters;
    std::function<bool(const QByteArray& hash)> ready;
    /// The shared file of @p root (32 B) someone asks for, empty: none known.
    std::function<QByteArray(const QByteArray& root)> hashOfRoot;
    AvailabilityLookup::Start<AvailabilityLookup::Ed3kDone> ask;
};

class PowerShare : public QObject {
    Q_OBJECT

public:
    PowerShare(UploadQueue* queue, SharedFileList* shared, QObject* parent = nullptr);
    /// Tests: with a lookup of their own.
    PowerShare(UploadQueue* queue, SharedFileList* shared, std::unique_ptr<AvailabilityLookup> lookup,
               QObject* parent = nullptr);
    ~PowerShare() override;

    /// {} without ed3k.
    void setEd3k(PowerShareEd3k side);
    /// The shared file an ed3k requester of @p root (32 B) is served, nullptr: none known.
    [[nodiscard]] const KnownFile* ed3kFile(const QByteArray& root) const;

    /// From CoreSession's 1 s branch; self-throttled. @p nowUtc in seconds.
    void process(uint64 nowMs, int64 nowUtc);

    /// Switch an automatic file by the rule; one without a keyword goes off at once. A state is held for kHoldMs, except that the
    /// copies limit ends it at once, and so does the first source count one set without.
    /// @p countPending: a lookup is due or under way, nothing is switched on before it is
    /// done: the server answers long before Kad, and one is often far off the other.
    static void evaluate(KnownFile& file, const PowerShareRule& rule, uint64 nowMs, int64 nowUtc,
                         bool countPending = false);
    [[nodiscard]] static PowerShareRule rule();

    static constexpr uint64 kEvaluateMs = 10'000;
    static constexpr uint64 kHoldMs = 30 * 60 * 1000;
    /// One lookup per this time, over all files: servers ban who searches too much.
    static constexpr uint64 kLookupPaceMs = 60'000;

private:
    /// Files someone asks for, with how many wait: eD2K's and ed3k's requesters.
    struct Wanted {
        KnownFile* file = nullptr;
        uint32 waiting = 0;
    };
    [[nodiscard]] std::vector<Wanted> wantedFiles();
    /// The keyword list changed: automatic files without one go off, asked for or not.
    void applyKeywords(const PowerShareRule& rule);
    void startLookup(const std::vector<Wanted>& wanted, const PowerShareRule& rule, uint64 nowMs, int64 nowUtc);
    [[nodiscard]] bool lookupDue(const KnownFile& file, int64 nowUtc) const;
    [[nodiscard]] KnownFile* fileFor(const QByteArray& hash) const;

    UploadQueue* m_queue;
    SharedFileList* m_shared;
    std::unique_ptr<AvailabilityLookup> m_lookup;
    PowerShareEd3k m_ed3k;
    std::vector<QByteArray> m_ed3kPartial;   // files with partial ed3k requesters last time
    QStringList m_keywords;
    QByteArray m_lookupHash;   // the last one asked about
    uint64 m_nextEvaluate = 0;
    uint64 m_nextLookup = 0;
};

} // namespace eMule
