#pragma once

/// @file DownloadDiagnosis.h
/// @brief Why a download is slow: what is known of it to a list of reasons, the main one first.
/// Pure; the daemon asks it with everything (GetDownloadInsight), the GUI's tooltip with the row.

#include "utils/Types.h"

#include <QtGlobal>

#include <vector>

namespace eMule {

/// Sent as int: append only.
enum class SlowReason : int {
    Paused = 0,
    Stopped,
    FilesMissing,     ///< its folder is not there (disk unplugged)
    Error,
    Checking,         ///< hashing, copying, moving
    NetworkOff,       ///< the network it runs on is not connected
    NoSources,
    AllQueued,        ///< n wait in the queues of n sources
    QueuesFull,       ///< n sources took us off, their queue is full
    NoNeededParts,    ///< n sources have nothing we miss
    OtherFile,        ///< n sources serve another of our files first
    Connecting,       ///< n sources are being asked
    LowId,            ///< our ID is low: sources with one cannot be reached
    LowToLow,         ///< n sources with a low ID out of reach
    PartsMissing,     ///< n parts no source has
    LimitReached,     ///< the download limit is used up; n: limit, bytes/s
    NoServer,         ///< not connected to a server: fewer sources found
    NoKad,
    SourcesSlow,      ///< n sources send, together of bytes/s: that is what they give
};

/// Networks that cannot reach our ports. Sent as int, or'ed: append only.
enum FirewalledNet : int {
    FirewalledEd2k = 1,   ///< Low ID
    FirewalledKad = 2,
    FirewalledEd3k = 4,
};

struct SlowFinding {
    SlowReason reason = SlowReason::NoSources;
    qint64 n = 0;
    qint64 of = 0;

    [[nodiscard]] bool operator==(const SlowFinding&) const = default;
};

struct DownloadFacts {
    enum class State { Running, Paused, Stopped, Missing, Error, Checking, Complete };
    State state = State::Running;
    bool networkUp = true;       ///< the download's own network (eD2K: a server or Kad)
    bool usesEd2k = false;       ///< asks eD2K sources: server, Kad and LowID matter
    bool serverUp = true;
    bool kadUp = true;
    bool lowId = false;
    int sources = 0;             ///< without those serving another file
    int sending = 0;
    int queued = 0;              ///< waiting in a queue that has room
    int queueFull = 0;
    int noParts = 0;
    int otherFile = 0;
    int connecting = 0;
    int lowToLow = 0;
    qint64 rate = 0;             ///< bytes/s
    int partsMissing = 0;        ///< parts we need and no source has
    qint64 limit = 0;            ///< of all downloads, bytes/s; 0: none
    qint64 totalRate = 0;        ///< of all downloads, bytes/s
};

/// The reasons that hold, the main one first; empty: complete.
[[nodiscard]] std::vector<SlowFinding> diagnoseDownload(const DownloadFacts& f);

} // namespace eMule
