#pragma once

/// @file PowerShare.h
/// @brief PowerShare: requesters of chosen files are served ahead of the normal queue.
///
/// Idea: MorphXT (ZZ upload system). The lane itself is in UploadQueue; a file's mode and
/// state are in KnownFile. This class runs the automatic mode: it switches files on and
/// off by complete sources and uploaded copies, and has the sources looked up.
/// Unlike MorphXT the sources are not only what our own requesters claim.

#include "files/AvailabilityLookup.h"
#include "transfer/PowerShareMode.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QObject>

#include <memory>

namespace eMule {

class KnownFile;
class SharedFileList;
class UploadQueue;

class PowerShare : public QObject {
    Q_OBJECT

public:
    PowerShare(UploadQueue* queue, SharedFileList* shared, QObject* parent = nullptr);
    /// Tests: with a lookup of their own.
    PowerShare(UploadQueue* queue, SharedFileList* shared, std::unique_ptr<AvailabilityLookup> lookup,
               QObject* parent = nullptr);
    ~PowerShare() override;

    /// From CoreSession's 1 s branch; self-throttled. @p nowUtc in seconds.
    void process(uint64 nowMs, int64 nowUtc);

    /// Switch an automatic file by the rule. A state is held for kHoldMs, except that the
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
    void startLookup(uint64 nowMs, int64 nowUtc);
    [[nodiscard]] bool lookupDue(const KnownFile& file, int64 nowUtc) const;
    [[nodiscard]] KnownFile* fileFor(const QByteArray& hash) const;

    UploadQueue* m_queue;
    SharedFileList* m_shared;
    std::unique_ptr<AvailabilityLookup> m_lookup;
    QByteArray m_lookupHash;   // the last one asked about
    uint64 m_nextEvaluate = 0;
    uint64 m_nextLookup = 0;
};

} // namespace eMule
