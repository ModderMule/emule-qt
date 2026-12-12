#pragma once

/// @file DownloadHistory.h
/// @brief Downloads that left the list, by id: one base for eD2K's cancelled.met, ed3k,
/// hoster and torrents.

#include "utils/Types.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QString>

#include <array>
#include <cstddef>
#include <optional>
#include <unordered_map>

namespace eMule {

/// Removed downloads, in cancelled.met's layout (MFC KnownFileList.cpp):
/// u8 0x0F, u8 version 1, u32 seed, u32 count, count x {16 B MD5(seed LE || id), u8 n, n tags}.
/// Keys are seeded hashes: the file names no file, link or torrent. Tags (MFC skips them):
/// kTagState (Downloaded only), kTagWhen (epoch s, lists with a cap).
///
/// Every entry, Downloaded too, counts while rememberCancelledFiles ("remember cancelled
/// downloads"): known.met's own pref governs known files only. Off forgets: not read, not
/// written back (MFC). The gate lives here so no caller can miss it. Main thread, but read().
class DownloadHistory {
    struct Key {
        std::array<uint8, 16> b{};
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept;
    };

public:
    enum class State : uint8 {
        Cancelled  = 0,   ///< removed unfinished
        Downloaded = 1,   ///< removed complete (hoster, torrent: no known list keeps it)
    };
    struct Entry {
        State state = State::Cancelled;
        uint32 when = 0;
    };
    /// A file as read(): move it to adopt().
    struct Contents {
        uint32 seed = 0;
        std::unordered_map<Key, Entry, KeyHash> entries;
        bool ok = true;           ///< false: damaged, no usable backup
        bool unsupported = false; ///< old layout: adopt() removes it
    };

    virtual ~DownloadHistory() = default;
    DownloadHistory(const DownloadHistory&) = delete;
    DownloadHistory& operator=(const DownloadHistory&) = delete;

    /// Reads @p path (a queued save counts), else its .bak. False: damaged, no usable backup.
    bool load(const QString& path);
    /// load()'s file read + parse, any thread. @p remembered: the pref, read on the owner's thread.
    [[nodiscard]] static Contents read(const QString& path, bool remembered);
    /// load()'s second half, on the owner's thread. Returns Contents::ok.
    bool adopt(const QString& path, Contents contents);
    /// The pref load() and read() go by.
    [[nodiscard]] static bool remembered();
    /// Through BackgroundFileWriter, the previous file kept as .bak.
    void save();
    /// Waits for the queued save (shutdown, tests).
    void flush() const;
    /// Drops what is in memory; the file stays.
    void unload();

    [[nodiscard]] const QString& path() const { return m_path; }
    [[nodiscard]] int count() const { return static_cast<int>(m_entries.size()); }
    [[nodiscard]] std::size_t memoryBytes() const;

protected:
    /// @p maxEntries 0: no cap, no times stored (eD2K, as MFC); else the oldest go first.
    /// The owner calls save() after a change.
    explicit DownloadHistory(int maxEntries);

    /// Remembers @p id (any bytes: MD4, root, URL, info hash) unless its pref is off.
    /// Downloaded is monotone. True: the list changed.
    bool record(QByteArrayView id, State state);
    /// nullopt: not remembered, or its pref is off.
    [[nodiscard]] std::optional<State> stateOf(QByteArrayView id) const;
    /// Added again on purpose. True: it was there.
    bool forget(QByteArrayView id);
    /// eD2K keeps cancelled.met while empty (MFC); the others leave no file (#105).
    [[nodiscard]] virtual bool keepsEmptyFile() const { return false; }

private:
    enum class Read { Ok, Missing, Damaged };

    [[nodiscard]] Key keyOf(QByteArrayView id) const;
    static Read parse(const QString& path, const QByteArray& data, Contents& out);
    [[nodiscard]] QByteArray serialize() const;
    /// Oldest out past the cap, never @p keep (just recorded; times are seconds and tie).
    void evict(const Key& keep);

    QString m_path;
    int m_maxEntries = 0;
    uint32 m_seed = 0;   ///< 0: none yet; minted on the first record, never at save
    std::unordered_map<Key, Entry, KeyHash> m_entries;
};

/// eD2K's cancelled.met: MD4 hashes, no cap (MFC), saved with known.met.
class Ed2kCancelledFiles final : public DownloadHistory {
public:
    Ed2kCancelledFiles() : DownloadHistory(0) {}
    void add(const uint8* md4) { record(view(md4), State::Cancelled); }
    [[nodiscard]] bool contains(const uint8* md4) const { return stateOf(view(md4)).has_value(); }

protected:
    [[nodiscard]] bool keepsEmptyFile() const override { return true; }

private:
    static QByteArrayView view(const uint8* md4) { return {reinterpret_cast<const char*>(md4), 16}; }
};

} // namespace eMule
