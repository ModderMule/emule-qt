#include "decode/YencDecoder.h"

#include <QCoreApplication>

#include <array>
#include <limits>
#include <optional>

#if EMULE_HAVE_RAPIDYENC
#  include <rapidyenc.h>
static_assert(sizeof(RapidYencDecoderState) <= sizeof(int),
              "YencDecoder::m_rapidState is too small for RapidYencDecoderState");
#endif

namespace eMule::usenet {

namespace {

bool s_lineModeForTests = false;

/// Cap for buffered non-payload lines in feedRaw() so a peer omitting LF cannot
/// exhaust memory.
constexpr qsizetype kMaxRawLineBytes = 64 * 1024;

#if EMULE_HAVE_RAPIDYENC
/// Both tables at once, thread-safe, once per process.
void ensureRapidInit()
{
    static const bool done = [] {
        rapidyenc_decode_init();
        rapidyenc_crc_init();
        return true;
    }();
    Q_UNUSED(done);
}
#endif

/// Reflected CRC-32 (poly 0xEDB88320) — the zip/gzip one, which is what yEnc's
/// pcrc32 is. Built once at first use.
[[maybe_unused]] const std::array<quint32, 256>& crcTable()
{
    static const std::array<quint32, 256> table = [] {
        std::array<quint32, 256> t{};
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    return table;
}

constexpr bool isHeaderSpace(char c)
{
    return c == ' ' || c == '\t';
}

/// Value of `key=` in a yEnc header line, up to the next space or tab. Returns
/// a view into @p line, so it must not outlive it. The key must start a word,
/// or "crc32=" would be found inside "pcrc32=".
std::optional<QByteArrayView> findHeaderValue(QByteArrayView line, const char* key)
{
    const QByteArrayView needle(key, static_cast<qsizetype>(qstrlen(key)));
    qsizetype at = line.indexOf(needle);
    while (at > 0 && !isHeaderSpace(line[at - 1]))
        at = line.indexOf(needle, at + 1);
    if (at < 0)
        return std::nullopt;
    const qsizetype from = at + needle.size();
    qsizetype to = from;
    while (to < line.size() && !isHeaderSpace(line[to]))
        ++to;
    return line.sliced(from, to - from);
}

QByteArrayView headerValue(QByteArrayView line, const char* key)
{
    return findHeaderValue(line, key).value_or(QByteArrayView{});
}

qint64 headerNumber(QByteArrayView line, const char* key, qint64 fallback = 0)
{
    const auto value = headerValue(line, key);
    if (value.isEmpty())
        return fallback;
    bool ok = false;
    const qint64 n = QByteArray(value.data(), value.size()).toLongLong(&ok);
    return ok ? n : fallback;
}

/// Plain non-negative decimal integer (digits only), or -1 when empty,
/// non-decimal, or wider than 18 digits.
qint64 parseDecimal(QByteArrayView value)
{
    if (value.isEmpty() || value.size() > 18)
        return -1;
    qint64 n = 0;
    for (const char c : value) {
        if (c < '0' || c > '9')
            return -1;
        n = n * 10 + (c - '0');
    }
    return n;
}

/// `key=` as a plain decimal number (digits only), or -1 when absent or not one.
qint64 headerDecimal(QByteArrayView line, const char* key)
{
    return parseDecimal(headerValue(line, key));
}

/// Strict 32-bit hex CRC parser: accepts optional 0x/0X prefix and redundant
/// leading zeros (keeping at least 1 digit), rejects non-hex chars and values
/// wider than 32 bits.
bool parseStrictHex32(QByteArrayView text, quint32& out)
{
    if (text.startsWith("0x") || text.startsWith("0X"))
        text = text.sliced(2);
    if (text.isEmpty())
        return false;
    while (text.size() > 1 && text.front() == '0')
        text = text.sliced(1);
    if (text.size() > 8)
        return false;

    quint32 parsed = 0;
    for (const char ch : text) {
        quint32 nibble = 0;
        if (ch >= '0' && ch <= '9')
            nibble = quint32(ch - '0');
        else if (ch >= 'a' && ch <= 'f')
            nibble = quint32(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F')
            nibble = quint32(ch - 'A' + 10);
        else
            return false;
        parsed = (parsed << 4) | nibble;
    }
    out = parsed;
    return true;
}

} // namespace

quint32 yencCrc32(quint32 crc, QByteArrayView data)
{
#if EMULE_HAVE_RAPIDYENC
    // Same polynomial as the table below -- tst_UsenetYenc pins both against
    // the standard "123456789" vector, so a divergence fails loudly.
    ensureRapidInit();
    return rapidyenc_crc(data.data(), size_t(data.size()), crc);
#else
    const auto& table = crcTable();
    quint32 c = crc ^ 0xFFFFFFFFu;
    for (const char ch : data)
        c = table[(c ^ static_cast<quint8>(ch)) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
#endif
}

YencDecoder::YencDecoder(Sink sink)
    : m_sink(std::move(sink))
{
}

void YencDecoder::reset()
{
    m_status = Status::NoBinaryData;
    m_sawBegin = false;
    m_sawPart = false;
    m_hasPartField = false;
    m_badPartField = false;
    m_partValid = true;
    m_escape = false;
    m_fileName.clear();
    m_beginLine.clear();
    m_fileSize = 0;
    m_offset = 0;
    m_endOffset = 0;
    m_part = 0;
    m_total = 0;
    m_decodedBytes = 0;
    m_expectedSize = -1;
    m_crc = 0;
    m_expectedCrc = 0;
    m_haveExpectedCrc = false;
    m_out.clear();
    m_rawData = false;
    m_sawEnd = false;
    m_limitExceeded = false;
    m_skipOverlongLine = false;
    m_overlongLineSeen = false;
    m_lineBuf.clear();
    // Must be cleared with m_escape, which it mirrors on the SIMD path: a
    // leftover escape state would silently corrupt the *next* article.
    m_rapidState = 0;
}

void YencDecoder::feedLine(QByteArrayView line)
{
    if (m_sawEnd)
        return;

    if (line.startsWith("=ybegin ")) {
        parseBegin(line);
        return;
    }
    if (line.startsWith("=ypart ")) {
        parsePart(line);
        return;
    }
    if (line.startsWith("=yend")) {
        parseEnd(line);
        return;
    }

    // Anything before =ybegin is the article's own headers (Subject:, From:,
    // ...), which BODY does not send but ARTICLE would. Ignore rather than
    // decode: treating them as payload corrupts the file silently.
    // A true multipart article (or malformed part=/total=) must also receive
    // =ypart before payload so it can never silently overwrite offset 0.
    if (!m_sawBegin || (requiresPartHeader() && !m_sawPart))
        return;

    decodeInto(line);
}

void YencDecoder::parseBegin(QByteArrayView line)
{
    m_sawBegin = true;
    m_status = Status::Incomplete;
    m_beginLine = line.toByteArray();

    m_hasPartField = false;
    m_badPartField = false;
    m_part = 0;
    m_total = 0;

    // name= runs to the end of the line, not to the next space -- filenames
    // contain spaces. Slice header fields before name= so tokens inside a
    // filename never spoof part=/total=/size=.
    qsizetype nameAt = line.indexOf(QByteArrayView("name=", 5));
    while (nameAt > 0 && !isHeaderSpace(line[nameAt - 1]))
        nameAt = line.indexOf(QByteArrayView("name=", 5), nameAt + 1);
    const QByteArrayView headerPrefix = nameAt >= 0 ? line.first(nameAt) : line;

    if (const auto partVal = findHeaderValue(headerPrefix, "part=")) {
        m_hasPartField = true;
        const qint64 part = parseDecimal(*partVal);
        if (part <= 0 || part > std::numeric_limits<int>::max())
            m_badPartField = true;
        else
            m_part = int(part);
    }
    if (const auto totalVal = findHeaderValue(headerPrefix, "total=")) {
        const qint64 total = parseDecimal(*totalVal);
        if (total <= 0 || total > std::numeric_limits<int>::max())
            m_badPartField = true;
        else
            m_total = int(total);
    }
    // size= before name= wins; some posters write it after name= (yEnc 1.3
    // allows any order), then take it from the whole line
    m_fileSize = findHeaderValue(headerPrefix, "size=") ? headerNumber(headerPrefix, "size=", 0)
                                                         : headerNumber(line, "size=", 0);

    // Some posters emit the =ypart header glued onto the same line, in which
    // case the name stops there and the rest is a real =ypart to parse
    // (usenet.md §2; NZBGet's Decoder.h::ParseName does the same).
    if (nameAt >= 0) {
        QByteArrayView tail = line.sliced(nameAt + 5);
        const qsizetype glued = tail.indexOf(QByteArrayView("=ypart ", 7));
        if (glued >= 0) {
            const QByteArrayView partHeader = tail.sliced(glued);
            tail = tail.first(glued);
            m_fileName = QString::fromUtf8(tail.data(), tail.size()).trimmed();
            parsePart(partHeader);
            return;
        }
        m_fileName = QString::fromUtf8(tail.data(), tail.size()).trimmed();
    }
}

void YencDecoder::parsePart(QByteArrayView line)
{
    m_sawPart = true;

    // begin is 1-BASED. The file offset is begin - 1, and getting this wrong
    // shifts every part by a byte while every CRC still passes -- they verify
    // the payload, not where it lands.
    const qint64 begin = headerDecimal(line, "begin=");
    const qint64 end = headerDecimal(line, "end=");
    // usenet.md §4: decimal begin and end, 1 <= begin <= end <= =ybegin size, glued or not;
    // else the article fails like a failed CRC-32 (checked at =yend)
    m_partValid = begin >= 1 && end >= begin
                  && (m_fileSize > 0 && end <= m_fileSize)
                  && (m_maxEnd <= 0 || end <= m_maxEnd);
    m_offset = begin > 0 ? begin - 1 : 0;
    m_endOffset = end > 0 ? end : 0;
}

void YencDecoder::parseEnd(QByteArrayView line)
{
    m_sawEnd = true;
    m_expectedSize = headerNumber(line, "size=", -1);

    // usenet.md §4: pcrc32 covers this part. A single-part post carries crc32,
    // which is then the same bytes (pcrc32 accepted too); on a multi-part post
    // crc32 is the whole file and says nothing about this article.
    const bool multipart = m_sawPart || requiresPartHeader();
    bool crcMalformed = false;
    auto crcText = headerValue(line, multipart ? "pcrc32=" : "crc32=");
    if (crcText.isEmpty() && !multipart)
        crcText = headerValue(line, "pcrc32=");
    if (!crcText.isEmpty()) {
        quint32 parsed = 0;
        if (parseStrictHex32(crcText, parsed)) {
            m_expectedCrc = parsed;
            m_haveExpectedCrc = true;
        } else {
            crcMalformed = true;
        }
    }

    if (!m_sawBegin) {
        m_status = Status::NoBinaryData;
        return;
    }
    if (m_overlongLineSeen) {
        m_status = Status::Malformed;
        return;
    }
    if (m_limitExceeded) {
        m_status = Status::SizeMismatch;
        return;
    }
    // usenet.md §4: decoded length must be =yend size; no size fails too
    if (m_expectedSize < 0 || m_expectedSize != m_decodedBytes) {
        m_status = Status::SizeMismatch;
        return;
    }
    // A true multipart article without =ypart has no valid file offset.
    if (requiresPartHeader() && !m_sawPart) {
        m_status = Status::SizeMismatch;
        return;
    }
    // =ypart: decoded length must be end - begin + 1 too (usenet.md §4, ruling 47).
    // m_offset is begin - 1, so that is end - m_offset. Missing/out-of-range begin/end fails.
    if (m_sawPart && (!m_partValid || m_endOffset - m_offset != m_decodedBytes)) {
        m_status = Status::SizeMismatch;
        return;
    }
    // usenet.md §4: a CRC that is there must be valid hex and match. Some
    // posters send none; absence is not failure (SABnzbd/NZBGet agree), the
    // size checks above and PAR2 / the member root still catch damage.
    if (crcMalformed || (m_haveExpectedCrc && m_expectedCrc != m_crc)) {
        m_status = Status::CrcMismatch;
        return;
    }
    m_status = Status::Ok;
}

void YencDecoder::decodeInto(QByteArrayView line)
{
    m_out.resize(line.size());
    char* out = m_out.data();
    qsizetype produced = 0;

#if EMULE_HAVE_RAPIDYENC
    {
        ensureRapidInit();

        // is_raw = 0. Read the flag the right way round: rapidyenc.h says "if
        // `is_raw` is non-zero, will also handle NNTP dot unstuffing" — so a 1
        // asks it to unstuff, it does not promise the input is already clean.
        //
        // NntpSocket::handleBodyLine has already restored the leading dot by the
        // time a line reaches here, so passing 1 unstuffs a second time and eats
        // one byte from every line whose first *encoded* byte is '.' — that is a
        // source byte of 0x04, which turns up constantly in binary data. The
        // damage is invisible until =yend's size check rejects the article, at
        // which point it is retried forever and the provider gets backed off.
        //
        // Only the SIMD path was affected; the scalar decoder below never
        // unstuffed. tst_UsenetYenc::decodesALineBeginningWithAnEncodedDot
        // pins it.
        auto* state = reinterpret_cast<RapidYencDecoderState*>(&m_rapidState);
        produced = qsizetype(rapidyenc_decode_ex(0, line.data(), out,
                                                 size_t(line.size()), state));
        emitDecoded(produced);
    }
#else
    for (qsizetype i = 0; i < line.size(); ++i) {
        auto ch = static_cast<quint8>(line[i]);

        if (m_escape) {
            // An '=' that ended the previous line escapes the first byte of
            // this one. This is the only state that crosses a line boundary.
            m_escape = false;
            out[produced++] = static_cast<char>(static_cast<quint8>(ch - 64 - 42));
            continue;
        }
        if (ch == '=') {
            if (i + 1 >= line.size()) {
                m_escape = true;
                continue;
            }
            ch = static_cast<quint8>(line[++i]);
            out[produced++] = static_cast<char>(static_cast<quint8>(ch - 64 - 42));
            continue;
        }
        out[produced++] = static_cast<char>(static_cast<quint8>(ch - 42));
    }

    emitDecoded(produced);
#endif
}

void YencDecoder::setLineModeForTests(bool on)
{
    s_lineModeForTests = on;
}

qsizetype YencDecoder::feedRaw(QByteArrayView wire, bool& ended)
{
    ended = false;
#if EMULE_HAVE_RAPIDYENC
    const bool blocks = !s_lineModeForTests;
#else
    const bool blocks = false;
#endif

    qsizetype pos = 0;
    while (pos < wire.size()) {
        if (m_rawData) {
            bool control = false;
            bool article = false;
            pos += decodeRawBlock(wire.sliced(pos), control, article);
            if (article) {
                ended = true;
                return pos;
            }
            if (control) {
                // "\r\n=y" consumed through the 'y': the rest of that line is a
                // control line, finished in line mode.
                m_rawData = false;
                m_lineBuf = QByteArrayLiteral("=y");
                m_rapidState = 0;   // RYDEC_STATE_CRLF for any later payload
            }
            continue;
        }

        if (m_skipOverlongLine) {
            const qsizetype nl = wire.indexOf('\n', pos);
            if (nl < 0)
                return wire.size();
            pos = nl + 1;
            m_skipOverlongLine = false;
            continue;
        }

        const qsizetype nl = wire.indexOf('\n', pos);
        if (nl < 0) {
            if (m_lineBuf.size() + (wire.size() - pos) > kMaxRawLineBytes) {
                m_overlongLineSeen = true;
                m_limitExceeded = true;
                m_status = Status::Malformed;
                m_lineBuf.clear();
                m_skipOverlongLine = true;
                return wire.size();
            }
            m_lineBuf.append(wire.sliced(pos));
            return wire.size();
        }

        const qsizetype lineChunkLen = nl + 1 - pos;
        if (m_lineBuf.size() + lineChunkLen > kMaxRawLineBytes) {
            m_overlongLineSeen = true;
            m_limitExceeded = true;
            m_status = Status::Malformed;
            m_lineBuf.clear();
            pos = nl + 1;
            continue;
        }

        QByteArrayView line = wire.sliced(pos, lineChunkLen);
        pos = nl + 1;
        if (!m_lineBuf.isEmpty()) {
            m_lineBuf.append(line);
            line = m_lineBuf;
        }

        switch (handleRawLine(line)) {
        case RawLine::Ended:
            m_lineBuf.clear();
            ended = true;
            return pos;
        case RawLine::Payload:
            if (blocks) {
                // The first payload line, CRLF included, then the rest as blocks.
                bool control = false;
                bool article = false;
                decodeRawBlock(line, control, article);
                m_rawData = true;
            }
            break;
        case RawLine::PayloadNext:
            m_rawData = blocks;
            break;
        case RawLine::Consumed:
            break;
        }
        m_lineBuf.clear();
    }
    return pos;
}

QString YencDecoder::statusText() const
{
    switch (m_status) {
    case Status::Incomplete:
        return QCoreApplication::translate("Usenet", "Article ended without =yend");
    case Status::Ok:
        return QCoreApplication::translate("Usenet", "OK");
    case Status::NoBinaryData:
        return QCoreApplication::translate("Usenet", "Article contains no yEnc data");
    case Status::CrcMismatch:
        return QCoreApplication::translate("Usenet", "CRC mismatch (article is corrupt)");
    case Status::SizeMismatch:
        return QCoreApplication::translate("Usenet", "Decoded size does not match =yend");
    case Status::Malformed:
        return QCoreApplication::translate("Usenet", "Malformed yEnc header");
    }
    return QCoreApplication::translate("Usenet", "Unknown");
}

// ---------------------------------------------------------------------------
// Private — feedRaw()
// ---------------------------------------------------------------------------

YencDecoder::RawLine YencDecoder::handleRawLine(QByteArrayView lineWithEol)
{
    QByteArrayView line = lineWithEol;
    while (line.endsWith('\n') || line.endsWith('\r'))
        line.chop(1);

    // A lone "." ends the block; any other leading dot was stuffed by the server.
    if (line == ".")
        return RawLine::Ended;
    if (line.startsWith('.'))
        line = line.sliced(1);

    // Anything after =yend is ignored until the terminating ".".
    if (m_sawEnd)
        return RawLine::Consumed;

    // =ybegin stays in line mode: =ypart may follow, and when it does not
    // (single-part posts) the next line is payload and says so itself.
    if (line.startsWith("=ybegin ")) {
        parseBegin(line);
        return RawLine::Consumed;
    }
    if (line.startsWith("=ypart ")) {
        parsePart(line);
        return RawLine::PayloadNext;
    }
    if (line.startsWith("=yend")) {
        parseEnd(line);
        return RawLine::Consumed;
    }

    // Headers before =ybegin and payload before =ypart on a multipart article
    // are not decoded.
    if (!m_sawBegin || (requiresPartHeader() && !m_sawPart))
        return RawLine::Consumed;

#if EMULE_HAVE_RAPIDYENC
    if (!s_lineModeForTests) {
        if (!line.startsWith("=y"))
            return RawLine::Payload;   // the caller decodes it, stuffed, as the first block
        // an escaped 0x0F, no control line: the block decoder would stop at it and the
        // line be lost
        decodeInto(line);
        if (m_rapidState != RYDEC_STATE_EQ)
            m_rapidState = RYDEC_STATE_CRLF;   // the line end was cut off
        return RawLine::PayloadNext;
    }
#endif
    decodeInto(line);
    return RawLine::Consumed;
}

qsizetype YencDecoder::decodeRawBlock(QByteArrayView wire, bool& control, bool& article)
{
    control = false;
    article = false;
#if EMULE_HAVE_RAPIDYENC
    ensureRapidInit();
    m_out.resize(wire.size());
    const void* src = wire.data();
    void* dst = m_out.data();
    auto* state = reinterpret_cast<RapidYencDecoderState*>(&m_rapidState);
    const RapidYencDecoderEnd end =
        rapidyenc_decode_incremental(&src, &dst, size_t(wire.size()), state);
    emitDecoded(static_cast<char*>(dst) - m_out.data());
    control = end == RYDEC_END_CONTROL;
    article = end == RYDEC_END_ARTICLE;
    return static_cast<const char*>(src) - wire.data();
#else
    Q_UNUSED(wire);
    return wire.size();   // unreachable: feedRaw() never enters block mode
#endif
}

void YencDecoder::emitDecoded(qsizetype produced)
{
    if (produced <= 0 || m_limitExceeded)
        return;
    if (requiresPartHeader() && !m_sawPart)
        return;

    // Enforce streaming size bounds before forwarding bytes to the sink so an
    // oversized single-part or multipart article cannot exhaust disk space
    // before =yend arrives. Single-part =ybegin size= is not used as a hard
    // streaming cap because some posters emit an inaccurate =ybegin size=;
    // m_maxEnd bounds streaming and parseEnd() verifies =yend size= and crc32.
    if (m_maxEnd > 0) {
        if (!m_partValid || m_offset > m_maxEnd
            || m_decodedBytes > m_maxEnd - m_offset
            || produced > m_maxEnd - m_offset - m_decodedBytes) {
            m_limitExceeded = true;
            m_status = Status::SizeMismatch;
            return;
        }
        if (m_sawPart && m_endOffset > 0
            && (m_decodedBytes > m_endOffset - m_offset
                || produced > m_endOffset - m_offset - m_decodedBytes)) {
            m_limitExceeded = true;
            m_status = Status::SizeMismatch;
            return;
        }
    }

    const QByteArrayView decoded(m_out.constData(), produced);
    m_crc = yencCrc32(m_crc, decoded);
    m_decodedBytes += produced;
    if (m_sink)
        m_sink(decoded);
}

} // namespace eMule::usenet
