#include "pch.h"
/// @file SevenZipScan.cpp
/// @brief 7z header listing — see SevenZipScan.h. Layout: 7zFormat.txt and lzma-specification.txt
///        of the LZMA SDK (public domain).

#include "archive/SevenZipScan.h"

#include <QtEndian>

#include <zlib.h>

#include <algorithm>
#include <array>
#include <vector>

namespace eMule {

namespace {

constexpr qint64 kSignatureHeader = 32;
/// packed or not; some 100'000s of files
constexpr quint64 kMaxHeader = 64 * 1024 * 1024;

constexpr quint64 kCopy = 0x00;
constexpr quint64 kLzma = 0x030101;
constexpr quint64 kAes = 0x06F10701;

// ---------------------------------------------------------------------------
// LZMA
// ---------------------------------------------------------------------------

using Prob = quint16;
constexpr Prob kHalf = 1024;

class RangeDecoder {
public:
    explicit RangeDecoder(const QByteArray& in)
        : m_in(in)
    {
        m_failed = next() != 0;
        for (int i = 0; i < 4; ++i)
            m_code = m_code << 8 | next();
        m_failed = m_failed || m_code == m_range;
    }

    [[nodiscard]] bool failed() const { return m_failed; }

    [[nodiscard]] unsigned bit(Prob& prob)
    {
        const quint32 bound = (m_range >> 11) * prob;
        unsigned symbol = 0;
        if (m_code < bound) {
            prob = static_cast<Prob>(prob + ((2048 - prob) >> 5));
            m_range = bound;
        } else {
            prob = static_cast<Prob>(prob - (prob >> 5));
            m_code -= bound;
            m_range -= bound;
            symbol = 1;
        }
        normalize();
        return symbol;
    }

    [[nodiscard]] quint32 direct(int bits)
    {
        quint32 out = 0;
        while (bits-- > 0) {
            m_range >>= 1;
            const bool one = m_code >= m_range;
            if (one)
                m_code -= m_range;
            normalize();
            out = out << 1 | quint32(one);
        }
        return out;
    }

    [[nodiscard]] unsigned tree(Prob* probs, int bits)
    {
        unsigned m = 1;
        for (int i = 0; i < bits; ++i)
            m = m << 1 | bit(probs[m]);
        return m - (1u << bits);
    }

    [[nodiscard]] unsigned reverseTree(Prob* probs, int bits)
    {
        unsigned m = 1;
        unsigned out = 0;
        for (int i = 0; i < bits; ++i) {
            const unsigned b = bit(probs[m]);
            m = m << 1 | b;
            out |= b << i;
        }
        return out;
    }

private:
    [[nodiscard]] quint8 next()
    {
        if (m_at >= m_in.size()) {
            m_failed = true;
            return 0;
        }
        return static_cast<quint8>(m_in.at(m_at++));
    }
    void normalize()
    {
        if (m_range < (1u << 24)) {
            m_range <<= 8;
            m_code = m_code << 8 | next();
        }
    }

    const QByteArray& m_in;
    qsizetype m_at = 0;
    quint32 m_range = 0xFFFFFFFFu;
    quint32 m_code = 0;
    bool m_failed = false;
};

struct LengthDecoder {
    Prob choice = kHalf;
    Prob choice2 = kHalf;
    std::array<std::array<Prob, 8>, 16> low;
    std::array<std::array<Prob, 8>, 16> mid;
    std::array<Prob, 256> high;

    LengthDecoder()
    {
        for (auto& l : low)
            l.fill(kHalf);
        for (auto& m : mid)
            m.fill(kHalf);
        high.fill(kHalf);
    }
    [[nodiscard]] unsigned decode(RangeDecoder& rc, unsigned posState)
    {
        if (rc.bit(choice) == 0)
            return rc.tree(low[posState].data(), 3);
        if (rc.bit(choice2) == 0)
            return 8 + rc.tree(mid[posState].data(), 3);
        return 16 + rc.tree(high.data(), 8);
    }
};

// ---------------------------------------------------------------------------
// Header fields
// ---------------------------------------------------------------------------

/// Reads past the end or nonsense: ok false from there on, zeros out.
class HeaderReader {
public:
    explicit HeaderReader(const QByteArray& data)
        : m_data(data)
    {
    }

    [[nodiscard]] bool ok() const { return m_ok; }
    void fail() { m_ok = false; }
    [[nodiscard]] qsizetype at() const { return m_at; }
    [[nodiscard]] qsizetype size() const { return m_data.size(); }

    bool need(quint64 n)
    {
        m_ok = m_ok && n <= static_cast<quint64>(m_data.size() - m_at);
        return m_ok;
    }
    quint8 byte() { return need(1) ? static_cast<quint8>(m_data.at(m_at++)) : 0; }
    void skip(quint64 n)
    {
        if (need(n))
            m_at += static_cast<qsizetype>(n);
    }
    void seek(qsizetype to) { m_at = to; }
    QByteArray bytes(quint64 n)
    {
        if (!need(n))
            return {};
        m_at += static_cast<qsizetype>(n);
        return m_data.mid(m_at - static_cast<qsizetype>(n), static_cast<qsizetype>(n));
    }
    template <typename T> T little()
    {
        if (!need(sizeof(T)))
            return 0;
        m_at += sizeof(T);
        return qFromLittleEndian<T>(m_data.constData() + m_at - sizeof(T));
    }
    /// 7z's NUMBER: the leading ones of the first byte say how many bytes follow
    quint64 number()
    {
        const quint8 first = byte();
        quint64 value = 0;
        quint8 mask = 0x80;
        for (int i = 0; i < 8; ++i, mask >>= 1) {
            if (!(first & mask))
                return value | static_cast<quint64>(first & (mask - 1)) << (8 * i);
            value |= static_cast<quint64>(byte()) << (8 * i);
        }
        return value;
    }
    /// How many of something of which each takes at least a byte or a bit of this header
    quint64 count()
    {
        const quint64 n = number();
        if (n > static_cast<quint64>(m_data.size()))
            fail();
        return m_ok ? n : 0;
    }
    std::vector<bool> bits(quint64 n)
    {
        std::vector<bool> out(n, false);
        quint8 value = 0;
        for (quint64 i = 0; i < n && m_ok; ++i) {
            if (i % 8 == 0)
                value = byte();
            out[i] = (value & (0x80 >> (i % 8))) != 0;
        }
        return out;
    }
    std::vector<bool> definedBits(quint64 n) { return byte() != 0 ? std::vector<bool>(n, true) : bits(n); }

private:
    const QByteArray& m_data;
    qsizetype m_at = 0;
    bool m_ok = true;
};

enum Id : quint64 {
    End = 0x00, Header = 0x01, ArchiveProperties = 0x02, AdditionalStreams = 0x03, MainStreams = 0x04,
    FilesInfo = 0x05, PackInfo = 0x06, UnpackInfo = 0x07, SubStreams = 0x08, Size = 0x09, Digests = 0x0A,
    FolderId = 0x0B, CodersUnpackSize = 0x0C, NumUnpackStream = 0x0D, EmptyStream = 0x0E, EmptyFile = 0x0F,
    Anti = 0x10, Names = 0x11, ModifiedTime = 0x14, WinAttributes = 0x15, EncodedHeader = 0x17
};

struct Stream {
    quint64 size = 0;
    quint32 crc = 0;
    bool hasCrc = false;
};

struct Folder {
    QList<quint64> methods;
    QByteArray properties;   ///< of the first coder
    qsizetype packedStreams = 0;
    qsizetype mainOut = 0;   ///< the out stream that is the folder's data
    QList<quint64> unpackSizes;
    Stream whole;
    QList<Stream> files;
    // where its packed data is, from the start of the file
    qint64 packStart = 0;
    qint64 packSize = 0;

    [[nodiscard]] bool encrypted() const { return methods.contains(kAes); }
    [[nodiscard]] bool stored() const { return methods.size() == 1 && methods.first() == kCopy; }
};

void readDigests(HeaderReader& r, const QList<Stream*>& streams)
{
    const std::vector<bool> defined = r.definedBits(static_cast<quint64>(streams.size()));
    for (qsizetype i = 0; i < streams.size(); ++i) {
        if (!defined[static_cast<size_t>(i)])
            continue;
        streams[i]->crc = r.little<quint32>();
        streams[i]->hasCrc = r.ok();
    }
}

[[nodiscard]] Folder readFolder(HeaderReader& r)
{
    constexpr quint64 kMaxStreams = 32;   // 7-Zip's own limit
    Folder f;
    const quint64 coders = r.number();
    if (coders == 0 || coders > kMaxStreams)
        r.fail();
    quint64 ins = 0;
    quint64 outs = 0;
    for (quint64 c = 0; c < coders && r.ok(); ++c) {
        const quint8 flags = r.byte();
        quint64 method = 0;
        if ((flags & 0x0F) > 8 || (flags & 0x80))
            r.fail();
        for (const char b : r.bytes(flags & 0x0F))
            method = method << 8 | static_cast<uchar>(b);
        const quint64 in = flags & 0x10 ? r.number() : 1;
        const quint64 out = flags & 0x10 ? r.number() : 1;
        if (in > kMaxStreams || out > kMaxStreams) {
            r.fail();
            break;
        }
        ins += in;
        outs += out;
        const QByteArray properties = flags & 0x20 ? r.bytes(r.number()) : QByteArray();
        if (c == 0)
            f.properties = properties;
        f.methods << method;
    }
    if (!r.ok() || outs == 0 || ins + 1 < outs) {
        r.fail();
        return f;
    }
    QList<quint64> bound;
    for (quint64 i = 0; i + 1 < outs; ++i) {
        (void)r.number();
        bound << r.number();
    }
    for (quint64 out = 0; out < outs; ++out) {
        if (!bound.contains(out))
            f.mainOut = static_cast<qsizetype>(out);
    }
    f.packedStreams = static_cast<qsizetype>(ins - (outs - 1));
    if (f.packedStreams > 1) {
        for (qsizetype i = 0; i < f.packedStreams; ++i)
            (void)r.number();
    }
    f.unpackSizes.resize(static_cast<qsizetype>(outs));
    return f;
}

[[nodiscard]] QList<Folder> readStreams(HeaderReader& r)
{
    QList<Folder> folders;
    QList<quint64> packSizes;
    quint64 packStart = 0;
    quint64 id = r.number();
    if (id == PackInfo) {
        packStart = r.number();
        packSizes.resize(static_cast<qsizetype>(r.count()));
        while ((id = r.number()) != End && r.ok()) {
            if (id == Size) {
                for (quint64& size : packSizes)
                    size = r.number();
            } else if (id == Digests) {
                QList<Stream> unused(packSizes.size());
                QList<Stream*> to;
                for (Stream& s : unused)
                    to << &s;
                readDigests(r, to);
            } else {
                r.fail();
            }
        }
        id = r.number();
    }
    if (id == UnpackInfo) {
        if (r.number() != FolderId)
            r.fail();
        const quint64 count = r.count();
        if (r.byte() != 0)   // kept elsewhere: never written
            r.fail();
        for (quint64 i = 0; i < count && r.ok(); ++i)
            folders << readFolder(r);
        if (r.number() != CodersUnpackSize)
            r.fail();
        for (Folder& f : folders) {
            for (quint64& size : f.unpackSizes)
                size = r.number();
            f.whole.size = f.unpackSizes.value(f.mainOut);
        }
        while ((id = r.number()) != End && r.ok()) {
            if (id != Digests) {
                r.fail();
                break;
            }
            QList<Stream*> to;
            for (Folder& f : folders)
                to << &f.whole;
            readDigests(r, to);
        }
        id = r.number();
    }
    for (Folder& f : folders)
        f.files = {f.whole};
    if (id == SubStreams) {
        id = r.number();
        if (id == NumUnpackStream) {
            quint64 total = 0;
            for (Folder& f : folders) {
                const quint64 n = r.count();
                total += n;
                if (total > static_cast<quint64>(r.size()))
                    r.fail();
                if (!r.ok())
                    return {};
                if (n != 1)
                    f.files = QList<Stream>(static_cast<qsizetype>(n));
            }
            id = r.number();
        }
        for (Folder& f : folders) {
            if (f.files.size() < 2)
                continue;
            quint64 rest = f.whole.size;
            for (qsizetype i = 0; i + 1 < f.files.size(); ++i) {
                const quint64 size = id == Size ? r.number() : 0;
                if (size > rest)
                    r.fail();
                f.files[i].size = size;
                rest -= std::min(size, rest);
            }
            f.files.last().size = rest;
        }
        if (id == Size)
            id = r.number();
        while (id != End && r.ok()) {
            if (id != Digests) {
                r.fail();
                break;
            }
            QList<Stream*> to;   // the ones the folder's own CRC does not cover
            for (Folder& f : folders) {
                for (Stream& s : f.files) {
                    if (f.files.size() != 1 || !f.whole.hasCrc)
                        to << &s;
                }
            }
            readDigests(r, to);
            id = r.number();
        }
        id = r.number();
    }
    if (id != End)
        r.fail();

    constexpr quint64 kFar = quint64(1) << 62;
    quint64 at = packStart;
    qsizetype next = 0;
    for (Folder& f : folders) {
        quint64 size = 0;
        for (qsizetype i = 0; i < f.packedStreams; ++i, ++next) {
            const quint64 one = packSizes.value(next);
            if (next >= packSizes.size() || one > kFar || size + one > kFar)
                r.fail();
            size += r.ok() ? one : 0;
        }
        if (at > kFar || size > kFar - at) {
            r.fail();
            break;
        }
        f.packStart = kSignatureHeader + static_cast<qint64>(at);
        f.packSize = static_cast<qint64>(size);
        at += size;
    }
    return r.ok() ? folders : QList<Folder>();
}

/// UTF-16 up to its zero
[[nodiscard]] QString readName(HeaderReader& r)
{
    QString name;
    while (const char16_t c = r.little<quint16>())
        name += QChar(c);
    return name;
}

void readFiles(HeaderReader& r, const QList<Folder>& folders, const SevenZipInput& input, ArchiveScanResult& result)
{
    const quint64 count = r.count();
    if (!r.ok())
        return;
    QList<ArchiveScanEntry> entries(static_cast<qsizetype>(count));
    std::vector<bool> empty(count, false);
    std::vector<bool> emptyFile;
    std::vector<bool> anti;
    while (const quint64 id = r.number()) {
        const quint64 size = r.number();
        if (!r.need(size))
            return;
        const qsizetype end = r.at() + static_cast<qsizetype>(size);
        switch (id) {
        case EmptyStream:
            empty = r.bits(count);
            break;
        case EmptyFile:
            emptyFile = r.bits(static_cast<quint64>(std::ranges::count(empty, true)));
            break;
        case Anti:
            anti = r.bits(static_cast<quint64>(std::ranges::count(empty, true)));
            break;
        case Names:
            if (r.byte() != 0)
                r.fail();
            for (ArchiveScanEntry& e : entries)
                e.name = readName(r);
            break;
        case ModifiedTime:
        case WinAttributes: {
            const std::vector<bool> defined = r.definedBits(count);
            if (r.byte() != 0)
                r.fail();
            for (quint64 i = 0; i < count && r.ok(); ++i) {
                if (!defined[i])
                    continue;
                ArchiveScanEntry& e = entries[static_cast<qsizetype>(i)];
                if (id == ModifiedTime) {
                    constexpr qint64 kUnixEpochMs = 11'644'473'600'000;   // from 1601
                    e.modified = QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(r.little<quint64>() / 10'000) - kUnixEpochMs);
                } else {
                    const quint32 attributes = r.little<quint32>();
                    e.readOnly = (attributes & 0x01) != 0;
                    e.hidden = (attributes & 0x02) != 0;
                }
            }
            break;
        }
        default:
            break;
        }
        if (!r.ok())
            return;
        r.seek(end);
    }

    qsizetype folder = 0;
    qsizetype inFolder = 0;
    qint64 offset = 0;   // in the folder's unpacked data
    size_t emptyIndex = 0;
    for (quint64 i = 0; i < count; ++i) {
        ArchiveScanEntry& e = entries[static_cast<qsizetype>(i)];
        if (empty[i]) {
            const size_t at = emptyIndex++;
            if (at < anti.size() && anti[at])
                continue;   // deletes a file, holds none
            e.directory = at >= emptyFile.size() || !emptyFile[at];
            if (e.directory && !e.name.endsWith(u'/'))
                e.name += u'/';
            result.entries.append(e);
            continue;
        }
        while (folder < folders.size() && inFolder >= folders.at(folder).files.size()) {
            ++folder;
            inFolder = 0;
            offset = 0;
        }
        if (folder >= folders.size()) {
            r.fail();
            return;
        }
        const Folder& f = folders.at(folder);
        const Stream& s = f.files.at(inFolder++);
        e.size = s.size;
        e.crc = s.crc;
        e.hasCrc = s.hasCrc;
        e.encrypted = f.encrypted();
        // where in a packed folder a file starts is not told: whole with its folder only
        e.complete = f.stored() && s.size <= static_cast<quint64>(f.packSize)
            ? input.present(f.packStart + offset, static_cast<qint64>(s.size))
            : input.present(f.packStart, f.packSize);
        offset += static_cast<qint64>(s.size);
        result.passwordProtected = result.passwordProtected || e.encrypted;
        result.solid = result.solid || (f.files.size() > 1 && !f.stored());
        result.entries.append(e);
    }
}

} // namespace

bool isSevenZip(const QByteArray& head)
{
    return head.startsWith(QByteArrayView("7z\xBC\xAF\x27\x1C", 6));
}

void scanSevenZip(const SevenZipInput& input, ArchiveScanResult& result)
{
    using Status = ArchiveScanResult::Status;
    result.type = ArchiveScanType::SevenZip;
    result.status = Status::NoTableOfContents;
    const auto start = input.read(0, kSignatureHeader);
    if (!start)
        return;
    const auto offset = qFromLittleEndian<quint64>(start->constData() + 12);
    const auto size = qFromLittleEndian<quint64>(start->constData() + 20);
    const auto crc = qFromLittleEndian<quint32>(start->constData() + 28);
    if (size == 0) {   // no files
        result.status = offset == 0 ? Status::Ok : Status::NoTableOfContents;
        return;
    }
    const auto room = static_cast<quint64>(std::max<qint64>(0, input.size - kSignatureHeader));
    if (size > kMaxHeader || offset > room || size > room - offset)
        return;
    const auto found = input.read(kSignatureHeader + static_cast<qint64>(offset), static_cast<qint64>(size));
    if (!found)
        return;
    QByteArray header = *found;
    if (crc32(0, reinterpret_cast<const Bytef*>(header.constData()), static_cast<uInt>(header.size())) != crc)
        return;

    const auto unknown = [&result] {
        result = {};   // libarchive may know
    };
    // a packed header may hold another one
    for (int depth = 0; depth < 4; ++depth) {
        HeaderReader r(header);
        const quint64 id = r.number();
        if (id == Header) {
            quint64 part = r.number();
            if (part == ArchiveProperties) {
                while (r.number() != End && r.ok())
                    r.skip(r.number());
                part = r.number();
            }
            if (part == AdditionalStreams) {
                (void)readStreams(r);
                part = r.number();
            }
            QList<Folder> folders;
            if (part == MainStreams) {
                folders = readStreams(r);
                part = r.number();
            }
            if (part == FilesInfo && r.ok()) {
                readFiles(r, folders, input, result);
                part = r.number();
            }
            if (!r.ok() || part != End) {
                unknown();
                return;
            }
            result.status = Status::Ok;
            return;
        }
        if (id != EncodedHeader) {
            unknown();
            return;
        }
        const QList<Folder> folders = readStreams(r);
        if (!r.ok() || folders.size() != 1) {
            unknown();
            return;
        }
        const Folder& f = folders.first();
        if (f.encrypted()) {
            result.passwordProtected = true;
            result.status = Status::HeadersEncrypted;
            return;
        }
        if (f.methods.size() != 1 || f.packSize > static_cast<qint64>(kMaxHeader) || f.whole.size > kMaxHeader
            || (!f.stored() && f.methods.first() != kLzma)) {
            unknown();
            return;
        }
        const auto packed = input.read(f.packStart, f.packSize);
        if (!packed)
            return;
        const auto plain = f.stored() ? packed : unpackLzma(*packed, f.properties, static_cast<qint64>(f.whole.size));
        if (!plain || (f.whole.hasCrc && crc32(0, reinterpret_cast<const Bytef*>(plain->constData()),
                                               static_cast<uInt>(plain->size())) != f.whole.crc))
            return;
        header = *plain;
    }
    unknown();
}

std::optional<QByteArray> unpackLzma(const QByteArray& packed, const QByteArray& properties, qint64 size)
{
    if (properties.size() != 5 || size < 0 || static_cast<uchar>(properties.at(0)) >= 9 * 5 * 5)
        return std::nullopt;
    const unsigned d = static_cast<uchar>(properties.at(0));
    const unsigned lc = d % 9;
    const unsigned lp = d / 9 % 5;
    const unsigned pb = d / 45;

    // probabilities, all starting at one half
    constexpr int kStates = 12;
    std::vector<Prob> literal(size_t(0x300) << (lc + lp), kHalf);
    std::array<Prob, kStates * 16> isMatch;
    std::array<Prob, kStates * 16> isRep0Long;
    std::array<Prob, kStates> isRep;
    std::array<Prob, kStates> isRepG0;
    std::array<Prob, kStates> isRepG1;
    std::array<Prob, kStates> isRepG2;
    std::array<Prob, 4 * 64> distanceSlots;
    std::array<Prob, 115> special;
    std::array<Prob, 16> align;
    isMatch.fill(kHalf);
    isRep0Long.fill(kHalf);
    isRep.fill(kHalf);
    isRepG0.fill(kHalf);
    isRepG1.fill(kHalf);
    isRepG2.fill(kHalf);
    distanceSlots.fill(kHalf);
    special.fill(kHalf);
    align.fill(kHalf);
    LengthDecoder matchLength;
    LengthDecoder repLength;

    RangeDecoder rc(packed);
    QByteArray out;
    out.reserve(static_cast<qsizetype>(size));
    std::array<quint32, 4> rep{};
    unsigned state = 0;
    while (out.size() < size) {
        if (rc.failed())
            return std::nullopt;
        const auto pos = static_cast<size_t>(out.size());
        const unsigned posState = pos & ((1u << pb) - 1);
        if (rc.bit(isMatch[state * 16 + posState]) == 0) {
            const unsigned previous = pos ? static_cast<uchar>(out.back()) : 0;
            const size_t context = ((pos & ((1u << lp) - 1)) << lc) + (previous >> (8 - lc));
            Prob* probs = &literal[0x300 * context];
            unsigned symbol = 1;
            if (state >= 7) {
                if (rep[0] >= pos)
                    return std::nullopt;
                unsigned match = static_cast<uchar>(out.at(static_cast<qsizetype>(pos - rep[0] - 1)));
                while (symbol < 0x100) {
                    const unsigned matchBit = match >> 7 & 1;
                    match <<= 1;
                    const unsigned b = rc.bit(probs[((1 + matchBit) << 8) + symbol]);
                    symbol = symbol << 1 | b;
                    if (matchBit != b)
                        break;
                }
            }
            while (symbol < 0x100)
                symbol = symbol << 1 | rc.bit(probs[symbol]);
            out.append(static_cast<char>(symbol & 0xFF));
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            continue;
        }
        unsigned length = 0;
        if (rc.bit(isRep[state]) != 0) {
            if (rc.bit(isRepG0[state]) == 0) {
                if (rc.bit(isRep0Long[state * 16 + posState]) == 0) {
                    if (rep[0] >= pos)
                        return std::nullopt;
                    out.append(out.at(static_cast<qsizetype>(pos - rep[0] - 1)));
                    state = state < 7 ? 9 : 11;
                    continue;
                }
            } else {
                const size_t which = rc.bit(isRepG1[state]) == 0 ? 1 : 2 + rc.bit(isRepG2[state]);
                std::rotate(rep.begin(), rep.begin() + which, rep.begin() + which + 1);
            }
            length = repLength.decode(rc, posState);
            state = state < 7 ? 8 : 11;
        } else {
            std::rotate(rep.begin(), rep.begin() + 3, rep.end());
            length = matchLength.decode(rc, posState);
            state = state < 7 ? 7 : 10;
            const unsigned slot = rc.tree(&distanceSlots[std::min(length, 3u) * 64], 6);
            rep[0] = slot;
            if (slot >= 4) {
                const int bits = static_cast<int>(slot >> 1) - 1;
                rep[0] = (2 | (slot & 1)) << bits;
                if (slot < 14)
                    rep[0] += rc.reverseTree(&special[rep[0] - slot], bits);
                else {
                    rep[0] += rc.direct(bits - 4) << 4;
                    rep[0] += rc.reverseTree(align.data(), 4);
                }
            }
            if (rep[0] == 0xFFFFFFFFu)
                return std::nullopt;   // an end mark before the end
        }
        if (rep[0] >= pos)
            return std::nullopt;
        const auto last = std::min<qint64>(size, static_cast<qint64>(pos) + length + 2);
        for (auto at = static_cast<qint64>(pos); at < last; ++at)
            out.append(out.at(static_cast<qsizetype>(at - rep[0] - 1)));
    }
    if (rc.failed())
        return std::nullopt;
    return out;
}

} // namespace eMule
