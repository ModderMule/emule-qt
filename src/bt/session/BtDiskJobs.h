#pragma once

/// @file BtDiskJobs.h
/// @brief What libtorrent's disk threads still have to do, by kind and save folder.
///
/// libtorrent's session ends only after its last disk job; one read on a slow network mount
/// holds it for a minute. At the end of the core a read is worth nothing, a write is: this
/// tells them apart (BtSession::waitForWrites()). Counted by BtJoinDiskIo. Thread-safe.

#include <QString>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace eMule::bt {

class BtDiskJobs {
public:
    enum class Kind : std::uint8_t {
        Read,
        Hash,
        Check,      ///< resume data against the files
        Close,      ///< files closed, nothing of ours left to write
        // lost or half done when cut off:
        Write,      ///< blocks in the cache included
        Move,       ///< storage, rename, data out of the part file
        Delete,
        PartFile,   ///< close of a part file whose index is not written yet
        Count
    };

    /// One torrent's storage.
    class Place {
    public:
        explicit Place(std::string path) : m_path(std::move(path)) {}

        /// libtorrent asked for its end, or paused it: writes come again after a resume
        void setStopped() { m_stopped = true; }
        /// Files not wanted: their blocks go to a part file
        void setPartFile() { m_partFile = true; }
        void noteWrite()
        {
            m_stopped = false;
            ++m_writes;
        }
        /// Close, or PartFile when blocks came since the last one
        [[nodiscard]] Kind closeKind() const;

    private:
        friend class BtDiskJobs;
        const std::string m_path;
        std::array<std::atomic<int>, std::size_t(Kind::Count)> m_jobs{};
        std::atomic<bool> m_stopped{false};
        std::atomic<bool> m_partFile{false};
        std::atomic<std::uint64_t> m_writes{0};
        std::atomic<std::uint64_t> m_indexed{0};   ///< m_writes the part file's index covers
    };
    using PlacePtr = std::shared_ptr<Place>;
    /// The job counts as open until the last copy is gone
    using Token = std::shared_ptr<void>;

    [[nodiscard]] PlacePtr addPlace(std::string path);
    [[nodiscard]] static Token begin(const PlacePtr& place, Kind kind);

    /// The session ends now: libtorrent stops every torrent next. On its network thread
    void setEnding() { m_ending = true; }
    /// Session ending and every torrent asked to end: what is open now is all there will
    /// be. A pause stops a torrent too, so the places alone do not tell
    [[nodiscard]] bool allStopped() const;
    /// Jobs that must not be cut off
    [[nodiscard]] int mustFinish() const;
    /// "2 writes, 5 reads (/Volumes/nas/Torrents)", for the log; empty: none open
    [[nodiscard]] QString summary() const;

private:
    [[nodiscard]] static constexpr bool isMust(Kind kind) { return kind >= Kind::Write; }
    [[nodiscard]] std::vector<PlacePtr> places() const;

    std::atomic<bool> m_ending{false};
    mutable std::mutex m_mutex;
    std::vector<std::weak_ptr<Place>> m_places;
};

} // namespace eMule::bt
