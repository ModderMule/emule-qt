#include "pch.h"
/// @file IPFilter.cpp
/// @brief IP range filter implementation — replaces MFC CIPFilter.

#include "ipfilter/IPFilter.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/TimeUtils.h"
#include "utils/AtomicFile.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/ArgStr.h"
#include "utils/SystemMemory.h"

#include <QCoreApplication>
#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>
#include <QRegularExpression>
#include <QTimeZone>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <queue>
#include <string_view>
#include <vector>



namespace eMule {

namespace {

// ---------------------------------------------------------------------------
// Range-key helpers — let one merge algorithm serve both families
// ---------------------------------------------------------------------------

using V6Key = std::array<uint8, 16>;

constexpr uint64 kMiB = 1024 * 1024;
constexpr uint64 kMaxListBytes = 512 * kMiB;
constexpr uint64 kMaxListBytesLowRam = 64 * kMiB;
/// A "4 GB" machine reports less: firmware and graphics keep some
constexpr uint64 kLowRamBytes = 3584 * kMiB;

/// std::array compares lexicographically, which for network-order bytes is numeric
/// order, so the keys need no conversion — only successor/predecessor.
[[nodiscard]] uint32 keyNext(uint32 k) { return k + 1; }
[[nodiscard]] uint32 keyPrev(uint32 k) { return k - 1; }
[[nodiscard]] bool keyIsMax(uint32 k) { return k == UINT32_MAX; }

[[nodiscard]] V6Key keyNext(V6Key k)
{
    for (int i = 15; i >= 0; --i) {
        if (++k[static_cast<size_t>(i)] != 0)
            break;      // no carry out of this byte
    }
    return k;
}

[[nodiscard]] V6Key keyPrev(V6Key k)
{
    for (int i = 15; i >= 0; --i) {
        if (k[static_cast<size_t>(i)]-- != 0)
            break;      // no borrow out of this byte
    }
    return k;
}

[[nodiscard]] bool keyIsMax(const V6Key& k)
{
    return std::all_of(k.begin(), k.end(), [](uint8 b) { return b == 0xFF; });
}

// ---------------------------------------------------------------------------
// sortAndMergeRanges — shared by the IPv4 and IPv6 tables
// ---------------------------------------------------------------------------
//
// Normalises the table into sorted, disjoint segments. Where ranges overlap, the lowest
// (strictest) level wins. The lookup only ever inspects the single entry with the largest
// start <= the address, so nothing may stay nested or out of order.
//
// Boundary sweep: cut the key space at every range start and every end+1, and give each
// piece the strictest range covering it. Pairwise merging against the last output entry
// is not enough — a third range starting inside an already split one lands out of order.
template <typename Entry>
void sortAndMergeRanges(std::vector<Entry>& entries, bool& modified)
{
    if (entries.size() < 2)
        return;

    using Key = decltype(Entry::start);

    std::erase_if(entries, [](const Entry& e) { return e.end < e.start; });

    // Published lists mostly come in order: nothing to do then, or at least no sort
    const auto mergeable = [](const Entry& a, const Entry& b) {
        return b.start <= a.end || (a.level == b.level && keyNext(a.end) == b.start);
    };
    if (std::adjacent_find(entries.begin(), entries.end(), mergeable) == entries.end())
        return;

    const auto before = [](const Entry& a, const Entry& b) {
        if (a.start != b.start)
            return a.start < b.start;
        if (a.end != b.end)
            return a.end < b.end;
        return a.level < b.level;
    };
    if (!std::is_sorted(entries.begin(), entries.end(), before))
        std::sort(entries.begin(), entries.end(), before);

    std::vector<Key> cuts;
    cuts.reserve(entries.size() * 2);
    for (const Entry& e : entries) {
        cuts.push_back(e.start);
        if (!keyIsMax(e.end))
            cuts.push_back(keyNext(e.end));
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    // Ranges covering the current cut, strictest on top; ended ones are dropped lazily.
    const auto weaker = [&entries](size_t a, size_t b) {
        if (entries[a].level != entries[b].level)
            return entries[a].level > entries[b].level;
        return a > b;
    };
    std::priority_queue<size_t, std::vector<size_t>, decltype(weaker)> active(weaker);

    std::vector<Entry> merged;
    merged.reserve(entries.size());
    size_t next = 0;

    for (size_t c = 0; c < cuts.size(); ++c) {
        const Key from = cuts[c];
        while (next < entries.size() && entries[next].start == from)
            active.push(next++);
        while (!active.empty() && entries[active.top()].end < from)
            active.pop();
        if (active.empty())
            continue;

        const Entry& top = entries[active.top()];
        // No later cut means the covering range runs to the top of the key space.
        const Key to = c + 1 < cuts.size() ? keyPrev(cuts[c + 1]) : top.end;

        if (!merged.empty() && merged.back().level == top.level
            && !keyIsMax(merged.back().end) && keyNext(merged.back().end) == from)
        {
            merged.back().end = to;
            continue;
        }
        const bool whole = top.start == from && top.end == to;
        merged.push_back(Entry{from, to, top.level, whole ? top.hits : 0, top.desc});
    }

    const bool same = merged.size() == entries.size()
        && std::equal(merged.begin(), merged.end(), entries.begin(),
                      [](const Entry& a, const Entry& b) {
                          return a.start == b.start && a.end == b.end && a.level == b.level;
                      });
    if (!same)
        modified = true;

    entries = std::move(merged);
}

/// Zero every bit after @p prefixLen, giving the first address of the prefix.
[[nodiscard]] V6Key prefixFloor(V6Key addr, int prefixLen)
{
    for (int bit = prefixLen; bit < 128; ++bit)
        addr[static_cast<size_t>(bit / 8)] &= static_cast<uint8>(~(0x80u >> (bit % 8)));
    return addr;
}

/// Set every bit after @p prefixLen, giving the last address of the prefix.
[[nodiscard]] V6Key prefixCeiling(V6Key addr, int prefixLen)
{
    for (int bit = prefixLen; bit < 128; ++bit)
        addr[static_cast<size_t>(bit / 8)] |= static_cast<uint8>(0x80u >> (bit % 8));
    return addr;
}

/// Parse an IPv6 literal into 16 network-order bytes. Rejects IPv4 and hostnames.
[[nodiscard]] bool parseV6Literal(const std::string& text, V6Key& out)
{
    const Address addr = Address::fromString(
        QString::fromLatin1(text.c_str(), static_cast<qsizetype>(text.size())).trimmed());
    if (!addr.isIPv6())
        return false;
    out = addr.ipv6Bytes();
    return true;
}

[[nodiscard]] std::string trimmed(std::string s)
{
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.pop_back();
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.erase(s.begin());
    return s;
}

/// Lines of a text list or records of a binary one, read in blocks: a QIODevice call per
/// line takes minutes on a 100 MB list in a Debug build. Pointers, as checked iterators
/// cost there too.
class ListReader {
public:
    explicit ListReader(QIODevice& dev) : m_dev(dev), m_buf(kBlock) {}

    /// Next line without surrounding blanks; valid until the next call. Longer than
    /// kMaxLine: in pieces.
    bool next(std::string_view& line)
    {
        for (;;) {
            const char* from = m_buf.data() + m_pos;
            const size_t left = m_len - m_pos;
            const size_t scan = std::min(left, kMaxLine);
            const auto* nl = scan > 0 ? static_cast<const char*>(std::memchr(from, '\n', scan)) : nullptr;
            if (nl || scan == kMaxLine || (m_eof && left > 0)) {
                const char* to = nl ? nl : from + scan;
                m_pos += static_cast<size_t>(to - from) + (nl ? 1 : 0);
                while (to > from && (to[-1] == '\r' || to[-1] == ' ' || to[-1] == '\t'))
                    --to;
                while (from < to && (*from == ' ' || *from == '\t'))
                    ++from;
                line = std::string_view(from, static_cast<size_t>(to - from));
                return true;
            }
            if (m_eof)
                return false;
            fill();
        }
    }

    /// Next PeerGuardian2 record: null-terminated name, two big-endian bounds. False at
    /// the end or when the last one is cut off.
    bool nextP2b(std::string& name, uint32& start, uint32& end)
    {
        name.clear();
        for (;;) {
            const char* from = m_buf.data() + m_pos;
            const size_t left = m_len - m_pos;
            const auto* nul = left > 0 ? static_cast<const char*>(std::memchr(from, '\0', left)) : nullptr;
            const size_t len = nul ? static_cast<size_t>(nul - from) : left;
            name.append(from, len);
            m_pos += len + (nul ? 1 : 0);
            if (nul)
                break;
            if (!fill())
                return false;
        }
        uint32 bounds[2];
        while (m_len - m_pos < sizeof(bounds)) {
            if (!fill())
                return false;
        }
        std::memcpy(bounds, m_buf.data() + m_pos, sizeof(bounds));
        m_pos += sizeof(bounds);
        start = ntohl(bounds[0]);
        end = ntohl(bounds[1]);
        return true;
    }

private:
    /// Keep the unread rest, read on behind it; false at the end
    bool fill()
    {
        const size_t left = m_len - m_pos;
        if (left > 0)
            std::memmove(m_buf.data(), m_buf.data() + m_pos, left);
        m_pos = 0;
        m_len = left;
        const qint64 got = m_dev.read(m_buf.data() + left, static_cast<qint64>(m_buf.size() - left));
        if (got > 0)
            m_len += static_cast<size_t>(got);
        else
            m_eof = true;
        return !m_eof;
    }

    static constexpr size_t kBlock = 256 * 1024;
    static constexpr size_t kMaxLine = 4096;

    QIODevice& m_dev;
    std::vector<char> m_buf;
    size_t m_pos = 0;
    size_t m_len = 0;
    bool m_eof = false;
};

/// "2001:db8::/32", "a - b", or a bare literal → an inclusive range.
[[nodiscard]] bool parseV6RangeSpec(const std::string& spec, V6Key& start, V6Key& end)
{
    const std::string s = trimmed(spec);
    if (s.empty())
        return false;

    if (const auto slash = s.find('/'); slash != std::string::npos) {
        V6Key addr{};
        if (!parseV6Literal(s.substr(0, slash), addr))
            return false;
        const std::string lenText = trimmed(s.substr(slash + 1));
        if (lenText.empty()
            || lenText.find_first_not_of("0123456789") != std::string::npos)
            return false;
        const int prefixLen = std::atoi(lenText.c_str());
        if (prefixLen < 0 || prefixLen > 128)
            return false;
        start = prefixFloor(addr, prefixLen);
        end = prefixCeiling(addr, prefixLen);
        return true;
    }

    // "a - b". Only a dash flanked by whitespace can be a separator: a bare '-' is not
    // valid inside an IPv6 literal, but requiring the spaces keeps the intent explicit
    // and matches how every list in the wild writes it.
    if (const auto dash = s.find(" - "); dash != std::string::npos) {
        if (!parseV6Literal(s.substr(0, dash), start))
            return false;
        if (!parseV6Literal(s.substr(dash + 3), end))
            return false;
        return start <= end;
    }

    if (!parseV6Literal(s, start))
        return false;
    end = start;
    return true;
}

/// sscanf-like cursor (C locale): num3 = "%3u", skipWs = ' ' in a format
struct LineScan {
    const char* begin;
    const char* p;

    explicit LineScan(const char* s) : begin(s), p(s) {}

    void skipWs()
    {
        while (*p && std::isspace(static_cast<unsigned char>(*p)))
            ++p;
    }

    bool lit(char c)
    {
        if (*p != c)
            return false;
        ++p;
        return true;
    }

    bool num3(unsigned& v)
    {
        skipWs();
        const char* const s = p;
        unsigned r = 0;
        while (p - s < 3 && std::isdigit(static_cast<unsigned char>(*p)))
            r = r * 10 + static_cast<unsigned>(*p++ - '0');
        if (p == s)
            return false;
        v = r;
        return true;
    }

    /// "%3u.%3u.%3u.%3u - %3u.%3u.%3u.%3u"; false unless all 8 parsed
    bool v4Range(uint32& ip1, uint32& ip2)
    {
        unsigned u[8];
        for (int i = 0; i < 8; ++i) {
            if (!num3(u[i]))
                return false;
            if (i == 3) {
                skipWs();
                if (!lit('-'))
                    return false;
                skipWs();
            } else if (i != 7 && !lit('.')) {
                return false;
            }
        }
        ip1 = (u[0] << 24) | (u[1] << 16) | (u[2] << 8) | u[3];
        ip2 = (u[4] << 24) | (u[5] << 16) | (u[6] << 8) | u[7];
        return true;
    }

    /// "a.b.c.d" or "a.b.c.d/n" → an inclusive range
    bool v4Spec(uint32& ip1, uint32& ip2)
    {
        uint32 ip = 0;
        for (int i = 0; i < 4; ++i) {
            unsigned u = 0;
            if ((i > 0 && !lit('.')) || !num3(u) || u > 255)
                return false;
            ip = (ip << 8) | u;
        }
        unsigned bits = 32;
        if (*p == '/') {
            ++p;
            if (!num3(bits) || bits > 32)
                return false;
        }
        const uint32 host = bits == 0 ? UINT32_MAX : (uint32{1} << (32 - bits)) - 1;
        ip1 = ip & ~host;
        ip2 = ip | host;
        return true;
    }

    [[nodiscard]] size_t pos() const { return static_cast<size_t>(p - begin); }
};

[[nodiscard]] QString toQString(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

} // namespace

// ---------------------------------------------------------------------------
// IPFilterTexts
// ---------------------------------------------------------------------------

uint32 IPFilterTexts::add(std::string_view text)
{
    if (text.empty())
        return 0;
    constexpr size_t kRecent = 16384;   // power of two
    if (m_recent.empty())
        m_recent.assign(kRecent, 0);
    uint32& recent = m_recent[std::hash<std::string_view>{}(text) & (kRecent - 1)];
    if (recent != 0 && this->text(recent) == text)
        return recent;

    if (m_block.empty())
        m_block.assign(sizeof(uint32), '\0');   // 0 stays free for "no text"
    // past 4 GB: the range counts, not its text (lists are far below, maxListBytes)
    if (m_block.size() + sizeof(uint32) + text.size() > UINT32_MAX)
        return 0;
    const auto at = static_cast<uint32>(m_block.size());
    const auto len = static_cast<uint32>(text.size());
    m_block.append(reinterpret_cast<const char*>(&len), sizeof(len));
    m_block.append(text);
    recent = at;
    return at;
}

std::string_view IPFilterTexts::text(uint32 at) const
{
    if (at == 0)
        return {};
    uint32 len = 0;
    std::memcpy(&len, m_block.data() + at, sizeof(len));
    return {m_block.data() + at + sizeof(len), len};
}

void IPFilterTexts::clear()
{
    m_block = std::string();
    m_recent = std::vector<uint32>();
}

void IPFilterTexts::finish()
{
    m_block.shrink_to_fit();
    m_recent = std::vector<uint32>();
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

IPFilter::IPFilter(QObject* parent)
    : QObject(parent)
{
}

// ---------------------------------------------------------------------------
// Loading — public API
// ---------------------------------------------------------------------------

uint64 IPFilter::maxListBytes(std::optional<uint64> totalRam)
{
    // unknown RAM: the small limit
    return totalRam.value_or(0) < kLowRamBytes ? kMaxListBytesLowRam : kMaxListBytes;
}

uint64 IPFilter::maxListBytes()
{
    static const uint64 limit = [] {
        const auto ram = systemMemory();
        return maxListBytes(ram ? std::optional<uint64>(ram->total) : std::nullopt);
    }();
    return limit;
}

int IPFilter::loadFromDefaultFile(const QString& configDir)
{
    const QString path = QDir(configDir).filePath(
        QString::fromLatin1(kDefaultIPFilterFilename));
    m_refusedBytes = tooLargeBytes(path, listLimit());
    if (m_refusedBytes > 0)
        return entryCount();
    removeAllFilters();
    m_modified = false;
    if (!QFileInfo::exists(path) && !BackgroundFileWriter::instance().pending(path)) {
        logInfo(QStringLiteral("IP filter not loaded: \"%1\" not found, 0 entries").arg(path));
        return 0;
    }
    return loadFromFile(path);
}

void IPFilter::loadFromDefaultFileAsync(const QString& configDir, std::function<void(int entries)> done)
{
    QPointer<IPFilter> self(this);
    // switched off: not in memory, unless the IP Filter dialog shows it
    if (m_followsSwitch && !thePrefs.ipFilterEnabled() && m_editHolds == 0) {
        if (!isEmpty())
            removeAllFilters();
        else
            ++m_loadGen;   // a load still out must not bring them back
        m_refusedBytes = 0;
        QMetaObject::invokeMethod(this, [self, done = std::move(done)] {
            if (self && done)
                done(0);
        }, Qt::QueuedConnection);
        return;
    }
    const quint64 gen = ++m_loadGen;
    QThreadPool::globalInstance()->start([self, gen, imports = m_imports, limit = listLimit(), configDir, done = std::move(done)]() mutable {
        // parsed into a filter of the worker's own; its ranges are moved over
        struct Parsed {
            std::vector<IPFilterEntry> v4;
            std::vector<IPFilterEntry6> v6;
            IPFilterTexts texts;
            bool loaded = false;
            bool modified = false;
            uint64 refused = 0;
        };
        auto parsed = std::make_shared<Parsed>();
        const QString path = QDir(configDir).filePath(QString::fromLatin1(kDefaultIPFilterFilename));
        parsed->refused = tooLargeBytes(path, limit);
        if (parsed->refused == 0) {
            IPFilter tmp;
            tmp.setListLimit(limit);
            QObject::connect(&tmp, &IPFilter::filterLoaded, &tmp, [&parsed] { parsed->loaded = true; }, Qt::DirectConnection);
            tmp.loadFromDefaultFile(configDir);
            parsed->v4 = std::move(tmp.m_entries);
            parsed->v6 = std::move(tmp.m_entries6);
            parsed->texts = std::move(tmp.m_texts);
            parsed->modified = tmp.m_modified;
        }
        QMetaObject::invokeMethod(qApp, [self, gen, imports, parsed, done = std::move(done)] {
            if (!self)
                return;
            // done() asks for it; an older load says nothing about the newer one
            if (gen == self->m_loadGen)
                self->m_refusedBytes = parsed->refused;
            // else a newer load or a clear decides; refused: the ranges in use stay
            if (gen == self->m_loadGen && parsed->refused == 0) {
                // a list imported meanwhile stays (was: lost with the swap)
                const bool imported = imports != self->m_imports;
                if (imported) {
                    // their texts move over too
                    for (IPFilterEntry e : self->m_entries) {
                        e.desc = parsed->texts.add(self->description(e));
                        parsed->v4.push_back(e);
                    }
                    for (IPFilterEntry6 e : self->m_entries6) {
                        e.desc = parsed->texts.add(self->description(e));
                        parsed->v6.push_back(e);
                    }
                    parsed->loaded = true;
                }
                // swapped, not cleared first: peers would go unfiltered until the list is back
                self->m_entries = std::move(parsed->v4);
                self->m_entries6 = std::move(parsed->v6);
                self->m_texts = std::move(parsed->texts);
                self->m_lastHit = nullptr;
                self->m_lastHit6 = nullptr;
                self->m_modified = parsed->modified;
                if (imported)
                    self->sortAndMerge();
                if (parsed->loaded)
                    emit self->filterLoaded(self->entryCount());
                else
                    emit self->filterCleared();   // no file, or not readable
                emit self->filterChanged();
            }
            if (done)
                done(self->entryCount());
        }, Qt::QueuedConnection);
    });
}

void IPFilter::holdForEdit(const QString& configDir, std::function<void(int entries)> done)
{
    // off and not held yet: the ranges were dropped, read them for the dialog
    if (++m_editHolds == 1 && m_followsSwitch && !thePrefs.ipFilterEnabled()) {
        loadFromDefaultFileAsync(configDir, std::move(done));
        return;
    }
    QMetaObject::invokeMethod(this, [self = QPointer<IPFilter>(this), done = std::move(done)] {
        if (self && done)
            done(self->entryCount());
    }, Qt::QueuedConnection);
}

void IPFilter::releaseEdit()
{
    if (m_editHolds == 0 || --m_editHolds > 0)
        return;
    if (m_followsSwitch && !thePrefs.ipFilterEnabled()) {
        if (!isEmpty())
            removeAllFilters();   // unsaved edits go with it: the dialog asked first
        else
            ++m_loadGen;   // a load still out must not bring them back
    }
}

int IPFilter::loadFromFile(const QString& filePath)
{
    m_refusedBytes = tooLargeBytes(filePath, listLimit());
    if (m_refusedBytes > 0)
        return 0;
    const auto startTime = getTickCount();

    // A fresh download may still sit in the writer queue: read those bytes
    QFile disk(filePath);
    QBuffer queued;
    QIODevice* dev = &disk;
    if (auto data = BackgroundFileWriter::instance().pending(filePath)) {
        queued.setData(std::move(*data));
        dev = &queued;
    }
    QIODevice& file = *dev;
    if (!file.open(QIODevice::ReadOnly)) {
        logWarning(QStringLiteral("IP filter not loaded: can't open \"%1\" (%2)")
                       .arg(filePath, file.errorString()));
        return 0;
    }

    enum class FileType { Unknown, FilterDat, PeerGuardian, PeerGuardian2 };
    FileType fileType = FileType::Unknown;

    // Detect format by extension
    const QFileInfo fi(filePath);
    const QString ext = fi.suffix().toLower();
    const QString baseName = fi.completeBaseName().toLower();

    if (ext == u"p2p" || (baseName == u"guarding.p2p" && ext == u"txt")) {
        fileType = FileType::PeerGuardian;
    } else if (ext == u"prefix") {
        fileType = FileType::FilterDat;
    } else {
        // Check for PeerGuardian2 binary header: 0xFF 0xFF 0xFF 0xFF 'P' '2' 'B'
        static constexpr uint8 p2bHeader[] = { 0xFF, 0xFF, 0xFF, 0xFF, 'P', '2', 'B' };
        char header[sizeof(p2bHeader)];
        if (file.peek(header, sizeof(header)) == sizeof(header)
            && std::memcmp(header, p2bHeader, sizeof(p2bHeader)) == 0) {
            fileType = FileType::PeerGuardian2;
            file.skip(sizeof(p2bHeader)); // consume header
        }
    }

    int foundRanges = 0;
    int lineCount = 0;

    if (fileType == FileType::PeerGuardian2) {
        // Read version byte
        uint8 version = 0;
        if (file.read(reinterpret_cast<char*>(&version), 1) != 1
            || (version != 1 && version != 2)) {
            logWarning(QStringLiteral("IP filter not loaded: \"%1\" has unsupported PeerGuardian2 version %2")
                           .arg(argStr(filePath), argStr(version)));
            return 0;
        }
        // PeerGuardian2 has no standardised IPv6 record — both published versions store a
        // pair of 32-bit bounds. A v6 list therefore has to arrive in one of the text
        // formats; say so rather than silently filtering nothing.
        logInfo(QStringLiteral("IP filter: \"%1\" is PeerGuardian2 binary (IPv4 only) — "
                               "IPv6 ranges must come from a text list")
                    .arg(filePath));

        ListReader reader(file);
        std::string name;
        uint32 uStart = 0;
        uint32 uEnd = 0;
        while (reader.nextP2b(name, uStart, uEnd)) {
            ++lineCount;
            addIPRange(uStart, uEnd, kDefaultFilterLevel, name);
            ++foundRanges;
        }
    } else {
        // Text-based formats
        ListReader reader(file);
        std::string_view text;
        std::string line;
        while (reader.next(text)) {
            ++lineCount;

            // Skip comments
            if (text.empty() || text.front() == '#' || text.front() == '/')
                continue;
            line.assign(text);

            // IPv6 entries are recognised on their own, before the IPv4 length guard and
            // outside the v4 format-detection state machine below: "2001:db8::/32" is only
            // 13 characters, and a mixed-family list must not have its v4 detection thrown
            // off by a v6 line it cannot parse.
            {
                std::array<uint8, 16> v6Start{};
                std::array<uint8, 16> v6End{};
                uint32 v6Level = kDefaultFilterLevel;
                std::string v6Desc;
                if (parseIPv6Line(line, v6Start, v6End, v6Level, v6Desc)) {
                    addIPRange6(v6Start, v6End, v6Level, v6Desc);
                    ++foundRanges;
                    continue;
                }
            }

            // "1.2.3.0/24" or "1.2.3.4", alone or with ", level , description" or a comment:
            // any list may hold them, they decide no format
            {
                uint32 start = 0, end = 0, level = 0;
                std::string desc;
                if (parseIPv4SpecLine(line, start, end, level, desc)) {
                    addIPRange(start, end, level, desc);
                    ++foundRanges;
                    continue;
                }
            }

            // Skip lines too short to hold an IPv4 range
            if (line.size() < 15)
                continue;

            // Auto-detect format if unknown — keep trying on each line until detected
            if (fileType == FileType::Unknown) {
                // Strip HTML tags if present
                auto gt = line.find('>');
                auto lt = line.find('<');
                if (gt != std::string::npos && lt != std::string::npos) {
                    auto lastGt = line.rfind('>');
                    if (lastGt != std::string::npos)
                        line.erase(0, lastGt + 1);
                }

                uint32 ipA = 0, ipB = 0;
                if (LineScan(line.c_str()).v4Range(ipA, ipB)) {
                    fileType = FileType::FilterDat;
                } else {
                    auto colon = line.find(':');
                    if (colon != std::string::npos) {
                        if (LineScan(line.c_str() + colon + 1).v4Range(ipA, ipB))
                            fileType = FileType::PeerGuardian;
                    }
                }
                // Format still unknown — skip this line and try detection on the next
                if (fileType == FileType::Unknown)
                    continue;
            }

            uint32 start = 0, end = 0, level = 0;
            std::string desc;
            bool valid = false;

            if (fileType == FileType::FilterDat)
                valid = parseFilterDatLine(line, start, end, level, desc);
            else if (fileType == FileType::PeerGuardian)
                valid = parsePeerGuardianLine(line, start, end, level, desc);

            // If extension-based format fails on the first qualifying line,
            // reset to Unknown so auto-detection retries on the next line
            if (!valid && foundRanges == 0 && fileType != FileType::Unknown) {
                fileType = FileType::Unknown;
                continue;
            }

            if (valid) {
                addIPRange(start, end, level, desc);
                ++foundRanges;
            }
        }
    }

    sortAndMerge();
    ++m_imports;

    const auto elapsed = getTickCount() - startTime;
    logInfo(QStringLiteral("IP filter loaded: %1 entries from \"%2\" (%3 ranges found, %4 lines, %5 ms)")
                .arg(argStr(entryCount()),
                     argStr(filePath),
                     argStr(foundRanges),
                     argStr(lineCount),
                     argStr(elapsed)));

    emit filterLoaded(entryCount());
    emit filterChanged();
    return entryCount();
}

// ---------------------------------------------------------------------------
// List stamps — stated version / build date
// ---------------------------------------------------------------------------

namespace {

/// Stamps sit in the header; don't scan millions of ranges for one
constexpr qsizetype kStampScanBytes = 8192;
constexpr int kStampScanLines = 64;

/// "2026-11-01", "2026.11.01", "20261101", optionally "12:34[:56]" after it
[[nodiscard]] QDateTime parseStampDate(const QString& text)
{
    static const QRegularExpression re(QStringLiteral(
        R"((?<!\d)((?:19|20)\d\d)[-./]?(\d\d)[-./]?(\d\d)(?!\d)(?:[ T_]?(\d\d):?(\d\d)(?::?(\d\d))?)?)"));
    if (const auto m = re.match(text); m.hasMatch()) {
        const QDate date(m.captured(1).toInt(), m.captured(2).toInt(), m.captured(3).toInt());
        const QTime time = m.captured(4).isEmpty()
                               ? QTime(0, 0)
                               : QTime(m.captured(4).toInt(), m.captured(5).toInt(),
                                       m.captured(6).toInt());
        if (date.isValid() && time.isValid())
            return QDateTime(date, time, QTimeZone::UTC);
    }
    // "Sun, 01 Nov 2026 07:41:36 GMT"; Qt takes only numeric zones
    QString rfcText = text.trimmed();
    if (rfcText.endsWith(u" GMT") || rfcText.endsWith(u" UTC"))
        rfcText = rfcText.chopped(3) + QStringLiteral("+0000");
    const QDateTime rfc = QDateTime::fromString(rfcText, Qt::RFC2822Date);
    return rfc.isValid() ? rfc.toUTC() : QDateTime();
}

} // namespace

IPFilterListStamp IPFilter::listStamp(QByteArrayView data)
{
    static const QRegularExpression keyRe(QStringLiteral(
        R"(^(?:#|//|;)\s*(version|ver|updated|last[ -]?updated|last[ -]?modified|modified|date|generated|built|build|created)\b\s*[:=]?\s*(.*)$)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression numberRe(QStringLiteral(R"(^v?(\d{1,12})\b)"),
                                             QRegularExpression::CaseInsensitiveOption);

    IPFilterListStamp stamp;
    // PeerGuardian2 is binary: no comments
    if (data.startsWith("\xFF\xFF\xFF\xFF"))
        return stamp;
    const QByteArrayView head = data.first(std::min(data.size(), kStampScanBytes));
    int lines = 0;
    for (qsizetype pos = 0; pos < head.size() && lines < kStampScanLines; ++lines) {
        qsizetype end = head.indexOf('\n', pos);
        if (end < 0)
            end = head.size();
        const QString line = QString::fromLatin1(head.sliced(pos, end - pos)).trimmed();
        pos = end + 1;
        if (line.isEmpty())
            continue;
        const auto m = keyRe.match(line);
        if (!m.hasMatch()) {
            if (line.front().isDigit())
                break;   // ranges started: the header is over
            continue;
        }
        const QString value = m.captured(2).trimmed();
        if (const QDateTime built = parseStampDate(value); built.isValid()) {
            if (!stamp.built.isValid() || built > stamp.built)
                stamp.built = built;
            continue;
        }
        if (m.captured(1).startsWith(u"ver", Qt::CaseInsensitive) && stamp.version < 0)
            if (const auto n = numberRe.match(value); n.hasMatch())
                stamp.version = n.captured(1).toLongLong();
    }
    return stamp;
}

IPFilterListStamp IPFilter::listStampOf(const QString& filePath)
{
    if (auto queued = BackgroundFileWriter::instance().pending(filePath))
        return listStamp(*queued);
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return listStamp(file.read(kStampScanBytes));
}

int IPFilter::compareListStamps(const IPFilterListStamp& a, const IPFilterListStamp& b)
{
    if (a.built.isValid() && b.built.isValid())
        return a.built == b.built ? 0 : (a.built > b.built ? 1 : -1);
    if (a.version >= 0 && b.version >= 0)
        return a.version == b.version ? 0 : (a.version > b.version ? 1 : -1);
    return 0;
}

int IPFilter::compareListFiles(const QString& a, const QString& b)
{
    const IPFilterListStamp sa = listStampOf(a);
    const IPFilterListStamp sb = listStampOf(b);
    const bool comparable = (sa.built.isValid() && sb.built.isValid())
                            || (sa.version >= 0 && sb.version >= 0);
    if (comparable)
        return compareListStamps(sa, sb);
    const QDateTime ma = QFileInfo(a).lastModified(QTimeZone::UTC);
    const QDateTime mb = QFileInfo(b).lastModified(QTimeZone::UTC);
    if (!ma.isValid() || !mb.isValid() || ma == mb)
        return 0;
    return ma > mb ? 1 : -1;
}

// ---------------------------------------------------------------------------
// Saving
// ---------------------------------------------------------------------------

QString IPFilter::refusedText() const
{
    return QStringLiteral("The IP filter file is too large (%1 MB, the limit is %2 MB); it was not loaded")
        .arg(refusedMB(m_refusedBytes)).arg(listLimit() / kMiB);
}

bool IPFilter::saveToFile(const QString& filePath) const
{
    QByteArray out;

    for (const auto& entry : m_entries) {
        // Convert host-order IPs to dotted decimal via network byte order
        const uint32 netStart = htonl(entry.start);
        const uint32 netEnd = htonl(entry.end);
        const QByteArray startStr = ipstr(netStart).toLatin1();
        const QByteArray endStr = ipstr(netEnd).toLatin1();

        char buf[256];
        std::snprintf(buf, sizeof(buf), "%-15s - %-15s , %3u , %s\n",
                      startStr.constData(), endStr.constData(),
                      entry.level, std::string(description(entry)).c_str());
        out += buf;
    }

    // IPv6 ranges in the same shape, so parseIPv6Line reads back what we wrote. Written
    // as explicit bounds rather than CIDR: a merged range is not necessarily a prefix.
    for (const auto& entry : m_entries6) {
        const QByteArray startStr =
            Address::fromIPv6Bytes(entry.start.data()).toString().toLatin1();
        const QByteArray endStr =
            Address::fromIPv6Bytes(entry.end.data()).toString().toLatin1();

        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s - %s , %3u , %s\n",
                      startStr.constData(), endStr.constData(),
                      entry.level, std::string(description(entry)).c_str());
        out += buf;
    }

    // a binary list grows as text: one the next start refuses must not replace the file
    if (const uint64 limit = listLimit(); static_cast<uint64>(out.size()) > limit) {
        logError(QStringLiteral("IP filter not saved to %1: %2 MB, the limit is %3 MB")
                     .arg(argStr(filePath), argStr(static_cast<uint64>(out.size()) / kMiB), argStr(limit / kMiB)));
        return false;
    }

    // the caller wants the result (IPC reply): written here, no disk sync (AtomicFile),
    // an older queued copy dropped so it cannot land after this one
    BackgroundFileWriter::instance().discard(filePath);
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    AtomicFile file(filePath);
    if (!file.open(QIODevice::WriteOnly) || file.write(out) != out.size() || !file.commit()) {
        logError(QStringLiteral("Failed to write IP filter file %1: %2").arg(filePath, file.errorString()));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Filtering
// ---------------------------------------------------------------------------

// The level-less overloads take the *user's* filter level, not kDefaultFilterLevel.
// The two constants are unrelated and must not be confused: kDefaultFilterLevel is the
// level assigned to a list entry that carries no level column, while the preference is
// the threshold those entries are tested against.  Feeding the entry default back in as
// the threshold makes the test `level < filterLevel` read `100 < 100` for every such
// entry — which is every bare-CIDR line, every PeerGuardian line and every .p2b record —
// so the whole list would load and then block nothing.  MFC delegates the same way
// (srchybrid/IPFilter.cpp:378-380).
bool IPFilter::isFiltered(uint32 ip) const
{
    return isFiltered(ip, thePrefs.ipFilterLevel());
}

bool IPFilter::isFiltered(const Address& addr, uint32 filterLevel) const
{
    if (addr.isIPv4())
        return isFiltered(addr.toNetworkUint32(), filterLevel);
    if (addr.isIPv6())
        return isFilteredV6(addr, filterLevel);
    return false;   // null address
}

bool IPFilter::isFilteredV6(const Address& addr, uint32 filterLevel) const
{
    if (m_entries6.empty() || (m_followsSwitch && !thePrefs.ipFilterEnabled()))
        return false;

    const std::array<uint8, 16> key = addr.ipv6Bytes();

    // Same shape as the IPv4 lookup: find the first entry starting after the address,
    // step back one, and test that single candidate. sortAndMergeRanges guarantees no
    // entry is nested inside another, which is what makes one candidate sufficient.
    auto it = std::upper_bound(m_entries6.begin(), m_entries6.end(), key,
        [](const std::array<uint8, 16>& val, const IPFilterEntry6& entry) {
            return val < entry.start;
        });

    if (it != m_entries6.begin()) {
        --it;
        if (key >= it->start && key <= it->end && it->level < filterLevel) {
            it->hits++;
            m_lastHit6 = &(*it);
            m_lastHit = nullptr;
            m_lastHitAddress = addr;
            emit const_cast<IPFilter*>(this)->ipBlocked(
                addr, toQString(description(*it)));
            return true;
        }
    }

    return false;
}

bool IPFilter::isFiltered(const Address& addr) const
{
    return isFiltered(addr, thePrefs.ipFilterLevel());
}

bool IPFilter::isFiltered(uint32 ip, uint32 filterLevel) const
{
    if (m_entries.empty() || ip == 0 || (m_followsSwitch && !thePrefs.ipFilterEnabled()))
        return false;

    // Convert from network byte order to host byte order
    const uint32 hostIP = ntohl(ip);

    // Binary search: find the first entry whose start > hostIP, then check
    // the entry before it (or equal).
    auto it = std::upper_bound(m_entries.begin(), m_entries.end(), hostIP,
        [](uint32 val, const IPFilterEntry& entry) {
            return val < entry.start;
        });

    if (it != m_entries.begin()) {
        --it;
        if (hostIP >= it->start && hostIP <= it->end && it->level < filterLevel) {
            it->hits++;
            m_lastHit = &(*it);
            m_lastHit6 = nullptr;
            m_lastHitAddress = Address::fromNetworkOrder(ip);
            emit const_cast<IPFilter*>(this)->ipBlocked(
                Address::fromNetworkOrder(ip), toQString(description(*it)));
            return true;
        }
    }

    return false;
}

// ---------------------------------------------------------------------------
// Modification
// ---------------------------------------------------------------------------

void IPFilter::addIPRange(uint32 start, uint32 end, uint32 level,
                          const std::string& desc)
{
    m_entries.push_back(IPFilterEntry{start, end, level, 0, m_texts.add(desc)});
    m_modified = true;
}

void IPFilter::addIPRange6(const std::array<uint8, 16>& start,
                           const std::array<uint8, 16>& end, uint32 level,
                           const std::string& desc)
{
    if (end < start)
        return;
    m_entries6.push_back(IPFilterEntry6{start, end, level, 0, m_texts.add(desc)});
    m_modified = true;
}

bool IPFilter::removeFilter(int index)
{
    if (index < 0 || index >= static_cast<int>(m_entries.size()))
        return false;

    // If last hit points at this entry, clear it
    if (m_lastHit == &m_entries[static_cast<size_t>(index)])
        m_lastHit = nullptr;

    m_entries.erase(m_entries.begin() + index);
    m_modified = true;
    return true;
}

void IPFilter::removeAllFilters()
{
    ++m_loadGen;   // a load still out must not bring them back
    // swapped, not cleared: a list switched off keeps no RAM
    std::vector<IPFilterEntry>().swap(m_entries);
    std::vector<IPFilterEntry6>().swap(m_entries6);
    m_texts.clear();
    m_lastHit = nullptr;
    m_lastHit6 = nullptr;
    m_modified = false;
    emit filterCleared();
    emit filterChanged();
}

int IPFilter::removeRanges(std::vector<uint32> starts4, std::vector<std::array<uint8, 16>> starts6)
{
    std::ranges::sort(starts4);
    std::ranges::sort(starts6);
    const auto before = m_entries.size() + m_entries6.size();
    std::erase_if(m_entries, [&](const IPFilterEntry& e) {
        return std::ranges::binary_search(starts4, e.start);
    });
    std::erase_if(m_entries6, [&](const IPFilterEntry6& e) {
        return std::ranges::binary_search(starts6, e.start);
    });
    const int removed = static_cast<int>(before - (m_entries.size() + m_entries6.size()));
    if (removed > 0) {
        // Erasing moved entries: cached hit pointers dangle
        m_lastHit = nullptr;
        m_lastHit6 = nullptr;
        m_modified = true;
        packTexts();
        emit filterChanged();
    }
    return removed;
}

void IPFilter::logLastHit(QStringView context) const
{
    if (!thePrefs.logFilteredIPs() || !shouldLogHit(m_lastHitAddress))
        return;
    logDebug([&]() -> QString { return QStringLiteral("IPFilter: filtered %1 (%2) — %3; more from it are not logged for %4 min")
                 .arg(ipstr(m_lastHitAddress), lastHitDescription(), context.toString(), QString::number(kHitLogMs / 60000)); });
}

bool IPFilter::shouldLogHit(const Address& addr) const
{
    return m_hitLog.shouldLog(addr);
}

QString IPFilter::lastHitDescription() const
{
    if (m_lastHit)
        return toQString(description(*m_lastHit));
    if (m_lastHit6)
        return toQString(description(*m_lastHit6));
    return QStringLiteral("Not available");
}

// ---------------------------------------------------------------------------
// Sort & merge
// ---------------------------------------------------------------------------

void IPFilter::sortAndMerge()
{
    const auto before = m_entries.size() + m_entries6.size();
    sortAndMergeRanges(m_entries, m_modified);
    sortAndMergeRanges(m_entries6, m_modified);
    m_entries.shrink_to_fit();
    m_entries6.shrink_to_fit();
    if (m_entries.size() + m_entries6.size() < before)
        packTexts();
    else
        m_texts.finish();
    // The tables are rebuilt, so any cached hit pointer now dangles.
    m_lastHit = nullptr;
    m_lastHit6 = nullptr;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void IPFilter::packTexts()
{
    IPFilterTexts packed;
    for (IPFilterEntry& e : m_entries)
        e.desc = packed.add(description(e));
    for (IPFilterEntry6& e : m_entries6)
        e.desc = packed.add(description(e));
    packed.finish();
    m_texts = std::move(packed);
}

uint64 IPFilter::tooLargeBytes(const QString& filePath, uint64 limit)
{
    const auto queued = BackgroundFileWriter::instance().pending(filePath);
    const auto size = static_cast<uint64>(queued ? queued->size() : QFileInfo(filePath).size());
    if (size <= limit)
        return 0;
    logWarning(QStringLiteral("IP filter not loaded: \"%1\" is too large (%2 MB, the limit is %3 MB)")
                   .arg(argStr(filePath), argStr(refusedMB(size)), argStr(limit / kMiB)));
    return size;
}

// ---------------------------------------------------------------------------
// Line parsers (private, static)
// ---------------------------------------------------------------------------

bool IPFilter::parseFilterDatLine(const std::string& line, uint32& ip1,
                                  uint32& ip2, uint32& level, std::string& desc)
{
    // "%3u.%3u.%3u.%3u - %3u.%3u.%3u.%3u , %3u , %n"
    LineScan sc(line.c_str());
    // Store in host byte order (big-endian IP to uint32)
    if (!sc.v4Range(ip1, ip2))
        return false;
    parseLevelTail(line, sc.pos(), level, desc);
    return true;
}

bool IPFilter::parseIPv4SpecLine(const std::string& line, uint32& ip1,
                                 uint32& ip2, uint32& level, std::string& desc)
{
    LineScan sc(line.c_str());
    if (!sc.v4Spec(ip1, ip2))
        return false;
    sc.skipWs();
    if (*sc.p != '\0' && *sc.p != ',' && *sc.p != '#')
        return false;   // "a - b", or text
    parseLevelTail(line, sc.pos(), level, desc);
    return true;
}

void IPFilter::parseLevelTail(const std::string& line, size_t from, uint32& level, std::string& desc)
{
    LineScan sc(line.c_str());
    sc.p += from;

    unsigned uLevel = kDefaultFilterLevel;
    sc.skipWs();
    if (!sc.lit(',') || !sc.num3(uLevel)) {
        level = kDefaultFilterLevel;
        return;
    }

    level = uLevel;

    size_t descStart = 0;
    sc.skipWs();
    if (sc.lit(',')) {
        sc.skipWs();
        descStart = sc.pos();
    }

    if (descStart > 0 && descStart < line.size()) {
        desc = line.substr(descStart);
        // Trim trailing control chars
        while (!desc.empty() && static_cast<unsigned char>(desc.back()) < ' ')
            desc.pop_back();
    }
}

bool IPFilter::parseIPv6Line(const std::string& line, std::array<uint8, 16>& start,
                             std::array<uint8, 16>& end, uint32& level, std::string& desc)
{
    // Cheap reject first: this runs on every line of a v4 list. An IPv6 literal has two
    // colons at least, a PeerGuardian v4 line mostly the one after its description.
    const auto colon1 = line.find(':');
    if (colon1 == std::string::npos || line.find(':', colon1 + 1) == std::string::npos)
        return false;

    level = kDefaultFilterLevel;
    desc.clear();

    // Optional FilterDat-style tail: "<range> , <level> , <description>".
    std::string spec = line;
    if (const auto comma = spec.find(','); comma != std::string::npos) {
        const std::string tail = spec.substr(comma + 1);
        spec = spec.substr(0, comma);

        std::string levelText = tail;
        if (const auto comma2 = tail.find(','); comma2 != std::string::npos) {
            levelText = tail.substr(0, comma2);
            desc = trimmed(tail.substr(comma2 + 1));
        }
        levelText = trimmed(levelText);
        if (!levelText.empty()
            && levelText.find_first_not_of("0123456789") == std::string::npos) {
            level = static_cast<uint32>(std::atoi(levelText.c_str()));
        }
    }

    if (parseV6RangeSpec(spec, start, end))
        return true;

    // "<range> # note"; a PeerGuardian description may hold a '#' too, so only when this parses
    if (const auto hash = spec.find('#'); hash != std::string::npos
        && parseV6RangeSpec(trimmed(spec.substr(0, hash)), start, end))
        return true;

    // PeerGuardian style, "description:<range>". The description itself may contain
    // colons, and so does every IPv6 literal, so there is no unambiguous split — try the
    // whole string first (done above), then successively shorter suffixes. Trying longest
    // first matters: for a bare "2001:db8::/32" the suffix "db8::/32" is *also* a valid
    // address, and taking it would silently filter the wrong range.
    for (size_t colon = spec.find(':'); colon != std::string::npos;
         colon = spec.find(':', colon + 1)) {
        if (parseV6RangeSpec(spec.substr(colon + 1), start, end)) {
            std::string candidate = trimmed(spec.substr(0, colon));
            if (auto pos = candidate.find("PGIPDB"); pos != std::string::npos)
                candidate.erase(pos, 6);
            desc = trimmed(std::move(candidate));
            return true;
        }
    }

    return false;
}

bool IPFilter::parsePeerGuardianLine(const std::string& line, uint32& ip1,
                                     uint32& ip2, uint32& level, std::string& desc)
{
    // Format: "description:IP1 - IP2"
    const auto colon = line.rfind(':');
    if (colon == std::string::npos)
        return false;

    desc = line.substr(0, colon);
    // Remove "PGIPDB" marker if present
    if (auto pos = desc.find("PGIPDB"); pos != std::string::npos)
        desc.erase(pos, 6);
    // Trim whitespace
    while (!desc.empty() && (desc.back() == ' ' || desc.back() == '\t'))
        desc.pop_back();
    while (!desc.empty() && (desc.front() == ' ' || desc.front() == '\t'))
        desc.erase(desc.begin());

    if (!LineScan(line.c_str() + colon + 1).v4Range(ip1, ip2))
        return false;

    level = kDefaultFilterLevel;

    return true;
}

} // namespace eMule
