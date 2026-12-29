#pragma once

/// @file IPFilter.h
/// @brief IP range filter — replaces MFC CIPFilter.
///
/// Loads IP filter lists from disk (FilterDat, PeerGuardian text,
/// PeerGuardian2 binary), stores sorted ranges for O(log n) lookup,
/// and merges overlapping/adjacent ranges.

#include "net/Address.h"
#include "net/AddressLogLimiter.h"
#include "utils/Types.h"

#include <QDateTime>
#include <QObject>
#include <QString>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace eMule {

// ---------------------------------------------------------------------------
// IPFilterTexts — the descriptions of all ranges in one block
// ---------------------------------------------------------------------------
//
// A std::string each cost more than the range itself. Text is only ever added; a range
// that goes leaves its text until the owner packs the block again.
class IPFilterTexts {
public:
    /// Where @p text is, for text(). A text stored lately is found again; 0: empty.
    [[nodiscard]] uint32 add(std::string_view text);
    /// Valid until the next add() or clear().
    [[nodiscard]] std::string_view text(uint32 at) const;
    void clear();
    /// Loading is over: give back what only add() needs.
    void finish();
    [[nodiscard]] std::size_t memoryBytes() const { return m_block.capacity() + m_recent.capacity() * sizeof(uint32); }

private:
    std::string m_block;            ///< [length, 4 B][bytes] each
    std::vector<uint32> m_recent;   ///< by hash: where such a text was stored last
};

// ---------------------------------------------------------------------------
// IPFilterEntry — one blocked IP range (value type, replaces SIPFilter*)
// ---------------------------------------------------------------------------

struct IPFilterEntry {
    uint32 start = 0;       // Start IP (host byte order)
    uint32 end   = 0;       // End IP (host byte order)
    uint32 level = 100;     // Filter level (lower = more restrictive)
    mutable uint32 hits = 0; // Hit counter (logically mutable during lookup)
    uint32 desc = 0;        // ASCII description, IPFilter::description()
};

// ---------------------------------------------------------------------------
// IPFilterEntry6 — one blocked IPv6 range
// ---------------------------------------------------------------------------
//
// Kept in a table of its own rather than folded into IPFilterEntry through
// IPv4-mapped addresses: that would put v4 ranges under IPv6 comparison rules and
// silently change which IPv4 sources we accept, which the ipstr/isGoodIP split in
// net/Address.h already warns about. Two tables, one comparison rule each.
//
// Bounds are the 16 address bytes in network order, so the natural lexicographic
// ordering of std::array is numeric ordering — no conversion needed to sort or search.
struct IPFilterEntry6 {
    std::array<uint8, 16> start{};
    std::array<uint8, 16> end{};
    uint32 level = 100;
    mutable uint32 hits = 0;
    uint32 desc = 0;        // IPFilter::description()
};

/// Level given to a list entry whose line carries no level column (MFC
/// DFLT_FILTER_LEVEL, srchybrid/IPFilter.cpp:36).  This is an *entry* default, not the
/// threshold entries are compared against — that is thePrefs.ipFilterLevel().
inline constexpr uint32 kDefaultFilterLevel = 100;
inline constexpr auto kDefaultIPFilterFilename = "ipfilter.dat";

/// Version or build date a list states in its leading comment lines, e.g.
/// "# Version: 105", "# Updated: 2026-11-01", "// Date: 20261101 12:00".
/// Most lists carry none; then only the file times can tell two copies apart.
struct IPFilterListStamp {
    QDateTime built;        ///< stated build/update date (UTC)
    qint64 version = -1;    ///< stated plain version number
    [[nodiscard]] bool isValid() const { return built.isValid() || version >= 0; }
};

// ---------------------------------------------------------------------------
// IPFilter — QObject-based IP filter (replaces MFC CIPFilter)
// ---------------------------------------------------------------------------

class IPFilter : public QObject {
    Q_OBJECT

public:
    explicit IPFilter(QObject* parent = nullptr);
    ~IPFilter() override = default;

    // -- Loading & persistence ------------------------------------------------

    /// Largest list accepted, however it got here (download, import, file put into the
    /// config folder), on a machine with @p totalRam bytes: 64 MB below 4 GB, else 512 MB.
    /// MFC has no limit; ours keeps a huge list from eating the RAM.
    [[nodiscard]] static uint64 maxListBytes(std::optional<uint64> totalRam);
    /// The same for this machine.
    [[nodiscard]] static uint64 maxListBytes();
    /// Another limit for this filter (tests); 0 = maxListBytes().
    void setListLimit(uint64 bytes) { m_listLimit = bytes; }

    /// Load filter entries from a file. Returns number of entries loaded.
    /// Supports FilterDat (.dat/.prefix), PeerGuardian text (.p2p),
    /// and PeerGuardian2 binary formats. A list above the limit is refused: 0.
    int loadFromFile(const QString& filePath);

    /// Clear and reload from the default ipfilter.dat in configDir. A list above the limit
    /// is refused, the ranges in use stay.
    int loadFromDefaultFile(const QString& configDir);
    /// The same with the parse on a worker (was: the core thread, a list of MBs); the ranges
    /// go in on this thread, then @p done(entries). Not at all once this filter is gone.
    void loadFromDefaultFileAsync(const QString& configDir, std::function<void(int entries)> done = {});

    /// Tools › IP Filter open: a filter switched off reads its list anyway, for display and
    /// edit only (isFiltered() still says no). One hold per open dialog; @p done(entries)
    /// once the list is in.
    void holdForEdit(const QString& configDir, std::function<void(int entries)> done);
    /// Dialog closed: the last hold drops a list that is switched off from memory again.
    void releaseEdit();
    [[nodiscard]] bool isHeldForEdit() const { return m_editHolds > 0; }

    /// Size of the file the last load refused as above the limit; 0: it was not refused.
    [[nodiscard]] uint64 refusedBytes() const { return m_refusedBytes; }
    /// English reason for refusedBytes(), for the log and API errors.
    [[nodiscard]] QString refusedText() const;
    /// Megabytes of a refused size, rounded up: always above the limit shown next to it.
    [[nodiscard]] static uint64 refusedMB(uint64 bytes) { return (bytes + 0xFFFFF) >> 20; }
    /// The limit in force.
    [[nodiscard]] uint64 listLimit() const { return m_listLimit > 0 ? m_listLimit : maxListBytes(); }

    /// Save current filter list to a file in FilterDat format, atomically (no disk sync);
    /// false: not written (also when it would be above the load limit), the old file stays.
    bool saveToFile(const QString& filePath) const;

    /// Stamp in the comment lines at the top of a list (text formats only).
    [[nodiscard]] static IPFilterListStamp listStamp(QByteArrayView data);
    /// Same for a file on disk (or still queued in BackgroundFileWriter).
    [[nodiscard]] static IPFilterListStamp listStampOf(const QString& filePath);
    /// >0 when @p a is newer, <0 when older, 0 when equal or not comparable
    /// (one side unstamped, or one dated and the other numbered).
    [[nodiscard]] static int compareListStamps(const IPFilterListStamp& a,
                                               const IPFilterListStamp& b);
    /// >0 when list @p a is newer than list @p b: stated stamps first, file
    /// modification times when the stamps can't tell. 0 = can't tell.
    [[nodiscard]] static int compareListFiles(const QString& a, const QString& b);

    // -- Filtering ------------------------------------------------------------

    /// The app's eD2K filter obeys thePrefs.ipFilterEnabled(); other lists (BitTorrent) don't.
    /// Off: loadFromDefaultFileAsync() drops the ranges instead of reading the file.
    void setFollowsEnableSwitch(bool on) { m_followsSwitch = on; }

    /// Check if an IP (network byte order) is filtered at the given level.
    /// Returns true if the IP falls in a range with level < filterLevel.
    [[nodiscard]] bool isFiltered(uint32 ip, uint32 filterLevel) const;

    /// Convenience: check at the user's configured level, thePrefs.ipFilterLevel().
    /// Not kDefaultFilterLevel — see the note on the definition.
    [[nodiscard]] bool isFiltered(uint32 ip) const;

    /// Check if an Address is filtered at the given level. Dispatches to the per-family
    /// range table; both families are supported.
    [[nodiscard]] bool isFiltered(const Address& addr, uint32 filterLevel) const;

    /// Convenience: check Address at the user's configured level.
    [[nodiscard]] bool isFiltered(const Address& addr) const;

    /// Verbose-log the hit the last isFiltered() reported, if logFilteredIPs is on.
    /// @p context says what was dropped ("UDP packet", "Kad contact", ...).
    /// One line per address per kHitLogMs, whatever the protocol or port.
    void logLastHit(QStringView context) const;

    /// True once per @p addr per kHitLogMs: a filtered address is logged that often,
    /// whatever protocol, port or context it shows up on.
    [[nodiscard]] bool shouldLogHit(const Address& addr) const;

    static constexpr qint64 kHitLogMs = AddressLogLimiter::kWindowMs;

    // -- Modification ---------------------------------------------------------

    /// Add a single IP range (host byte order).
    void addIPRange(uint32 start, uint32 end, uint32 level,
                    const std::string& desc);

    /// Add a single IPv6 range. Bounds are 16 bytes in network order, @p start <= @p end.
    void addIPRange6(const std::array<uint8, 16>& start, const std::array<uint8, 16>& end,
                     uint32 level, const std::string& desc);

    /// Remove a specific filter entry by index. Returns true on success.
    bool removeFilter(int index);

    /// Remove all filter entries.
    void removeAllFilters();

    /// Remove the ranges starting at these bounds (v4 host order, v6 network bytes).
    /// Ranges are merged, so a start names one entry. Returns how many went.
    int removeRanges(std::vector<uint32> starts4, std::vector<std::array<uint8, 16>> starts6);

    // -- Accessors ------------------------------------------------------------

    /// Total across both families — what the UI and the load log report.
    [[nodiscard]] int entryCount() const
    {
        return static_cast<int>(m_entries.size() + m_entries6.size());
    }
    [[nodiscard]] int entryCountV4() const { return static_cast<int>(m_entries.size()); }
    [[nodiscard]] int entryCountV6() const { return static_cast<int>(m_entries6.size()); }
    [[nodiscard]] bool isEmpty() const { return m_entries.empty() && m_entries6.empty(); }
    [[nodiscard]] bool isModified() const { return m_modified; }

    [[nodiscard]] const std::vector<IPFilterEntry>& entries() const { return m_entries; }
    /// RAM of both range tables and their descriptions (estimate).
    [[nodiscard]] std::size_t memoryBytes() const
    {
        return m_entries.capacity() * sizeof(IPFilterEntry) + m_entries6.capacity() * sizeof(IPFilterEntry6)
               + m_texts.memoryBytes();
    }
    [[nodiscard]] const std::vector<IPFilterEntry6>& entries6() const { return m_entries6; }

    /// Of one of our entries(); valid until the ranges change.
    [[nodiscard]] std::string_view description(const IPFilterEntry& e) const { return m_texts.text(e.desc); }
    [[nodiscard]] std::string_view description(const IPFilterEntry6& e) const { return m_texts.text(e.desc); }

    [[nodiscard]] QString lastHitDescription() const;

    /// Sort by start IP and merge overlapping/adjacent ranges.
    void sortAndMerge();

signals:
    /// Emitted after a filter file is loaded.
    void filterLoaded(int count);
    /// Emitted when every range was dropped (also before each reload, and when the
    /// reload finds no file, which emits no filterLoaded).
    void filterCleared();
    /// Any change of the ranges: a load, a clear or ranges removed. Networks that keep
    /// their own copy (BitTorrent) or open connections (eD2K peers) re-check on it.
    void filterChanged();

    /// Emitted when an IP is blocked. Address-typed so IPv6 hits can be reported too.
    void ipBlocked(const Address& addr, const QString& description);

private:
    /// Size of @p filePath (or its queued copy) when above @p limit, logged; else 0.
    [[nodiscard]] static uint64 tooLargeBytes(const QString& filePath, uint64 limit);

    static bool parseFilterDatLine(const std::string& line, uint32& ip1,
                                   uint32& ip2, uint32& level, std::string& desc);
    /// "1.2.3.0/24" or a bare "1.2.3.4", optionally ", level , description" after it.
    static bool parseIPv4SpecLine(const std::string& line, uint32& ip1,
                                  uint32& ip2, uint32& level, std::string& desc);
    /// " , level , description" from @p from on; kDefaultFilterLevel without one.
    static void parseLevelTail(const std::string& line, size_t from, uint32& level, std::string& desc);
    static bool parsePeerGuardianLine(const std::string& line, uint32& ip1,
                                      uint32& ip2, uint32& level, std::string& desc);
    /// Recognises an IPv6 entry in any of the shapes real lists use — `2001:db8::/32`,
    /// `start - end`, a bare literal, each optionally preceded by `description:` and
    /// followed by `, level , description`. Returns false for anything else, including
    /// every IPv4 line, so it can be tried first without disturbing v4 detection.
    static bool parseIPv6Line(const std::string& line, std::array<uint8, 16>& start,
                              std::array<uint8, 16>& end, uint32& level, std::string& desc);

    [[nodiscard]] bool isFilteredV6(const Address& addr, uint32 filterLevel) const;

    /// The descriptions still in use into a new block: ranges that went leave theirs behind.
    void packTexts();

    std::vector<IPFilterEntry> m_entries;
    std::vector<IPFilterEntry6> m_entries6;
    IPFilterTexts m_texts;   ///< descriptions of both tables
    mutable const IPFilterEntry* m_lastHit = nullptr;
    mutable const IPFilterEntry6* m_lastHit6 = nullptr;
    mutable Address m_lastHitAddress;
    mutable AddressLogLimiter m_hitLog;   // ed3k's peer filter runs off the main thread
    bool m_modified = false;
    bool m_followsSwitch = false;
    int m_editHolds = 0;   ///< open IP Filter dialogs (holdForEdit)
    uint64 m_listLimit = 0;   ///< 0 = maxListBytes()
    uint64 m_refusedBytes = 0;
    quint64 m_loadGen = 0;   ///< newest loadFromDefaultFileAsync or clear
    quint64 m_imports = 0;   ///< loadFromFile() that read ranges: a load still out keeps them
};

} // namespace eMule
