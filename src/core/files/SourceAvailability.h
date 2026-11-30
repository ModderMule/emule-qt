#pragma once

/// @file SourceAvailability.h
/// @brief How many complete copies of a shared file are out there, as far as we know.
///        Feeds PowerShare's automatic mode (transfer/PowerShare.h).

#include "utils/Types.h"

#include <QByteArray>

#include <optional>

namespace eMule {

/// What the eD2K server, Kad and ed3k said about a file, by hash. Kept in known.met so the
/// 12 h between two asks holds across restarts. Counts include ourselves.
struct SourceAvailability {
    // Lookup types considered and discarded:
    // - Kad keyword search on the file name: its TAG_SOURCES is each publisher's own guess,
    //   our own one among them, and TAG_PUBLISHINFO counts partial holders too. Says less
    //   than the hash lookup and costs more.
    // - Asking each source as a downloader would (OP_SETREQFILEID -> OP_FILESTATUS, no slot
    //   request): exact for whoever answers, but one connection per source, blind to LowIDs
    //   we cannot reach, and peers may take the request for a fake download.
    // - ed3k keyword search: FileInfo.sources is the publisher's own word, like Kad's.
    struct Answer {
        uint32 askedAt = 0;      ///< UTC of the last ask, 0 = never
        uint32 answeredAt = 0;   ///< UTC of the last usable answer, 0 = none
        uint32 sources = 0;      ///< holders, partial ones included
        uint32 complete = 0;     ///< complete sources; the server only, else 0
    };

    /// The estimate by our own requesters (KnownFile::localSourceView()).
    struct LocalView {
        std::optional<uint32> complete;   ///< unset: no requester reported a count
        uint32 partialPeers = 0;          ///< requesters holding some parts, not all
        uint32 ed3kPartialPeers = 0;      ///< the same on ed3k
    };

    Answer server;   ///< one server, but it tells complete from partial
    Answer kad;      ///< everyone who published the hash; partial or complete unknown
    Answer ed3k;     ///< everyone who published the root; partial or complete unknown

    /// Each network is asked at most this often per file.
    static constexpr int64 kAskIntervalS = 12 * 3600;
    /// An older answer says nothing any more.
    static constexpr int64 kAnswerValidS = 36 * 3600;
    /// The server's complete share is applied to Kad from this many sources on.
    static constexpr uint32 kMinRatioSources = 3;

    [[nodiscard]] static bool due(const Answer& a, int64 now);
    /// Answered, and not too old to count.
    [[nodiscard]] static bool fresh(const Answer& a, int64 now);

    /// Complete sources including us: the highest of the local, server, Kad and ed3k figures —
    /// the same peers show up in all of them, so never summed. Kad's and ed3k's holders are first
    /// reduced to the likely complete ones: a hot release has many partial holders, which
    /// taken as complete would end PowerShare just when it is needed. Unset: unknown.
    [[nodiscard]] std::optional<uint32> estimate(const LocalView& local, int64 now) const;

    [[nodiscard]] bool isEmpty() const { return server.askedAt == 0 && kad.askedAt == 0 && ed3k.askedAt == 0; }
    void serialize(QByteArray& out) const;
    /// @p data from serialize(); false leaves this empty.
    bool deserialize(const QByteArray& data);
};

} // namespace eMule
