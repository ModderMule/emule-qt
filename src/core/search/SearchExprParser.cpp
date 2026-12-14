#include "pch.h"
/// @file SearchExprParser.cpp
/// @brief Search expression parser — port of MFC Parser.y + Scanner.l.
///
/// Hand-written recursive descent parser with integrated lexer,
/// replacing the original Bison/Yacc + Flex implementation.

#include "search/SearchExprParser.h"
#include "kademlia/KadMiscUtils.h"
#include "utils/OtherFunctions.h"
#include "protocol/ED2KLink.h"
#include "protocol/Tag.h"
#include "net/Packet.h"
#include "server/Server.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QRegularExpression>
#include <QString>

#include <algorithm>
#include <cstring>
#include <memory>


namespace eMule {

namespace {

constexpr qsizetype kMaxSearchOperators = 10;

// ---------------------------------------------------------------------------
// Token types — internal to the parser
// ---------------------------------------------------------------------------

enum class TokenType {
    String,       // keyword or quoted string
    And, Or, Not, // boolean operators
    OpEq,         // =
    OpLt,         // <
    OpLe,         // <=
    OpGt,         // >
    OpGe,         // >=
    OpNe,         // <>
    AtSize, AtType, AtExt,
    AtSources, AtComplete,
    AtBitrate, AtLength,
    AtCodec, AtRating,
    AtTitle, AtAlbum, AtArtist,
    ED2KLink,     // ed2k:// file link (hash extracted)
    LParen,       // (
    RParen,       // )
    Eof,
    Error
};

struct Token {
    TokenType type = TokenType::Eof;
    QByteArray str;
    uint64 num = 0;
};

// ---------------------------------------------------------------------------
// Character classification
// ---------------------------------------------------------------------------

/// Keyword characters: everything except space, quote, parens, and comparison ops.
/// Matches the original flex rule: [^ \"()<>=]
bool isKeywordChar(char c)
{
    return c != ' ' && c != '"' && c != '(' && c != ')'
        && c != '<' && c != '>' && c != '=' && c != '\0';
}

/// Case-insensitive prefix match with minimum match length.
/// Returns true if @p input (length @p inputLen) is an abbreviation of @p match
/// with at least @p minMatch characters. Replicates MFC opt_strnicmp().
bool prefixMatch(const char* input, int inputLen, const char* match, int minMatch)
{
    if (inputLen < minMatch)
        return false;
    int matchLen = static_cast<int>(std::strlen(match));
    if (inputLen > matchLen)
        return false;
    for (int i = 0; i < inputLen; ++i) {
        if (std::tolower(static_cast<unsigned char>(input[i]))
            != std::tolower(static_cast<unsigned char>(match[i])))
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Parser — recursive descent with integrated tokenizer
// ---------------------------------------------------------------------------

class Parser {
public:
    ParseResult parse(const QString& input, bool keepQuotedStrings)
    {
        m_utf8 = input.toUtf8();
        m_pos = m_utf8.constData();
        m_end = m_pos + m_utf8.size();
        m_keepQuotedStrings = keepQuotedStrings;
        m_errors.clear();

        ParseResult result;

        m_current = scanToken();

        if (m_current.type == TokenType::Eof)
            return result;

        if (m_current.type == TokenType::ED2KLink) {
            result.expr = SearchExpr(SearchAttr(m_current.str));
            m_current = scanToken();
        } else {
            result.expr = parseAndExpr();
        }

        if (m_current.type != TokenType::Eof && m_errors.isEmpty())
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Failed to parse search expression"));

        // More than 10 operators: MFC IDS_SEARCH_TOOCOMPLEX (SearchResultsWnd.cpp:768).
        // 10 is what the user may type; the filters add up to 12 more.
        if (m_errors.isEmpty()) {
            const auto ops = std::ranges::count_if(result.expr.m_expr, [](const SearchAttr& a) {
                return a.m_str == kSearchOpTokenAnd || a.m_str == kSearchOpTokenOr
                    || a.m_str == kSearchOpTokenNot;
            });
            if (ops > kMaxSearchOperators)
                addError(QCoreApplication::translate("eMule::SearchExprParser", "Expression too complex"));
        }

        result.errors = m_errors;
        return result;
    }

private:
    // -----------------------------------------------------------------------
    // Tokenizer
    // -----------------------------------------------------------------------

    void skipSpaces()
    {
        while (m_pos < m_end && *m_pos == ' ')
            ++m_pos;
    }

    /// Scan the next token in INITIAL context.
    Token scanToken()
    {
        skipSpaces();
        if (m_pos >= m_end)
            return {TokenType::Eof, {}, 0};

        char c = *m_pos;

        if (c == '(') { ++m_pos; return {TokenType::LParen, {}, 0}; }
        if (c == ')') { ++m_pos; return {TokenType::RParen, {}, 0}; }

        // Comparison operators
        if (c == '=') { ++m_pos; return {TokenType::OpEq, {}, 0}; }
        if (c == '<') {
            ++m_pos;
            if (m_pos < m_end) {
                if (*m_pos == '=') { ++m_pos; return {TokenType::OpLe, {}, 0}; }
                if (*m_pos == '>') { ++m_pos; return {TokenType::OpNe, {}, 0}; }
            }
            return {TokenType::OpLt, {}, 0};
        }
        if (c == '>') {
            ++m_pos;
            if (m_pos < m_end && *m_pos == '=') { ++m_pos; return {TokenType::OpGe, {}, 0}; }
            return {TokenType::OpGt, {}, 0};
        }

        // Dash → NOT
        if (c == '-') {
            ++m_pos;
            return {TokenType::Not, {}, 0};
        }

        // Quoted string
        if (c == '"')
            return scanQuotedString(false);

        // @ attributes
        if (c == '@')
            return scanAttribute();

        // ED2K link detection
        if (m_end - m_pos >= 14
            && std::strncmp(m_pos, "ed2k://|file|", 13) == 0) {
            return scanED2KLink();
        }

        // Keyword
        return scanKeyword();
    }

    /// Scan a quoted string. Handles escape sequences matching the original Scanner.l.
    Token scanQuotedString(bool inStringContext)
    {
        ++m_pos; // skip opening quote

        QByteArray str;
        while (m_pos < m_end && *m_pos != '"') {
            char c = *m_pos;
            if (c == '\n') {
                addError(QCoreApplication::translate("eMule::SearchExprParser", "Unterminated string"));
                return {TokenType::Error, {}, 0};
            }
            if (c == '\\') {
                ++m_pos;
                if (m_pos >= m_end) {
                    addError(QCoreApplication::translate("eMule::SearchExprParser", "Unterminated string"));
                    return {TokenType::Error, {}, 0};
                }
                c = *m_pos;
                switch (c) {
                case '\n': ++m_pos; continue;
                case 't':  str += '\t'; break;
                case 'n':  str += '\n'; break;
                case 'f':  str += '\f'; break;
                case 'r':  str += '\r'; break;
                case '\\': str += '\\'; break;
                case '"':  str += '"'; break;
                case '\'': str += '\''; break;
                case '?':  str += '?'; break;
                case 'v':  str += '\v'; break;
                case 'a':  str += '\a'; break;
                case 'b':  str += '\b'; break;
                case 'x': {
                    ++m_pos;
                    int val = 0;
                    int n = 0;
                    while (n < 3 && m_pos < m_end) {
                        int digit = -1;
                        c = *m_pos;
                        if (c >= '0' && c <= '9') digit = c - '0';
                        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
                        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
                        if (digit < 0) break;
                        val = val * 16 + digit;
                        ++m_pos;
                        ++n;
                    }
                    str += (n == 0) ? 'x' : static_cast<char>(val);
                    continue; // m_pos already advanced
                }
                default:
                    str += c;
                    break;
                }
                ++m_pos;
            } else {
                str += c;
                ++m_pos;
            }
        }

        // No closing quote: an error, as in MFC Scanner.l
        if (m_pos >= m_end) {
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Unterminated string"));
            return {TokenType::Error, {}, 0};
        }
        ++m_pos; // skip closing quote

        // Skip empty strings and empty quoted strings (matching original behavior)
        if (str.isEmpty())
            return scanToken();

        Token tok;
        tok.type = TokenType::String;
        if (m_keepQuotedStrings && !inStringContext)
            tok.str = '"' + str + '"';
        else
            tok.str = str;
        return tok;
    }

    /// Scan an unquoted keyword. Recognizes AND/OR/NOT as operators.
    Token scanKeyword()
    {
        const char* start = m_pos;
        while (m_pos < m_end && isKeywordChar(*m_pos))
            ++m_pos;

        int len = static_cast<int>(m_pos - start);
        if (len == 0)
            return scanToken(); // skip and retry

        QByteArray word(start, len);

        if (word == "AND") return {TokenType::And, {}, 0};
        if (word == "OR")  return {TokenType::Or, {}, 0};
        if (word == "NOT") return {TokenType::Not, {}, 0};

        return {TokenType::String, word, 0};
    }

    /// Scan an @attribute name. Supports minimum 3-character abbreviations.
    Token scanAttribute()
    {
        ++m_pos; // skip @

        const char* start = m_pos;
        while (m_pos < m_end && std::isalpha(static_cast<unsigned char>(*m_pos)))
            ++m_pos;

        int len = static_cast<int>(m_pos - start);
        if (len == 0) {
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Unknown search attribute '%1'").arg(u'@'));
            return {TokenType::Error, {}, 0};
        }

        if (prefixMatch(start, len, "size", 3))       return {TokenType::AtSize, {}, 0};
        if (prefixMatch(start, len, "type", 3))       return {TokenType::AtType, {}, 0};
        if (prefixMatch(start, len, "ext", 3))        return {TokenType::AtExt, {}, 0};
        if (prefixMatch(start, len, "availability", 3)
            || prefixMatch(start, len, "sources", 3))  return {TokenType::AtSources, {}, 0};
        if (prefixMatch(start, len, "complete", 3))    return {TokenType::AtComplete, {}, 0};
        if (prefixMatch(start, len, "bitrate", 3))     return {TokenType::AtBitrate, {}, 0};
        if (prefixMatch(start, len, "length", 3))      return {TokenType::AtLength, {}, 0};
        if (prefixMatch(start, len, "codec", 3))       return {TokenType::AtCodec, {}, 0};
        if (prefixMatch(start, len, "rating", 3))      return {TokenType::AtRating, {}, 0};
        if (prefixMatch(start, len, "title", 3))       return {TokenType::AtTitle, {}, 0};
        if (prefixMatch(start, len, "album", 3))       return {TokenType::AtAlbum, {}, 0};
        if (prefixMatch(start, len, "artist", 3))      return {TokenType::AtArtist, {}, 0};

        addError(QCoreApplication::translate("eMule::SearchExprParser", "Unknown search attribute '%1'")
                     .arg(u'@' + QString::fromUtf8(start, len)));
        return {TokenType::Error, {}, 0};
    }

    /// Scan an ed2k://|file|...|/ link, extract the hash.
    Token scanED2KLink()
    {
        const char* start = m_pos;

        // Scan until we find "|/" terminator or end of non-whitespace
        while (m_pos < m_end) {
            if (*m_pos == '|' && (m_pos + 1) < m_end && *(m_pos + 1) == '/') {
                m_pos += 2; // consume |/
                break;
            }
            if (*m_pos == ' ' || *m_pos == '\0')
                break;
            ++m_pos;
        }

        QString linkStr = QString::fromUtf8(start, static_cast<int>(m_pos - start));
        auto link = parseED2KLink(linkStr);
        if (!link || !std::holds_alternative<ED2KFileLink>(*link)) {
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Invalid eD2K file link"));
            return {TokenType::Error, {}, 0};
        }

        const auto& fileLink = std::get<ED2KFileLink>(*link);
        // Build "ed2k::<hexhash>" string matching original format
        QByteArray hashHex;
        hashHex.reserve(38); // "ed2k::" + 32 hex chars
        hashHex.append("ed2k::");
        for (size_t i = 0; i < 16; ++i) {
            constexpr char hexDigits[] = "0123456789abcdef";
            hashHex += hexDigits[static_cast<size_t>((fileLink.hash[i] >> 4) & 0x0F)];
            hashHex += hexDigits[static_cast<size_t>(fileLink.hash[i] & 0x0F)];
        }

        return {TokenType::ED2KLink, hashHex, 0};
    }

    // -----------------------------------------------------------------------
    // Context-sensitive value scanners (called by parser, not by scanToken)
    // -----------------------------------------------------------------------

    /// Read a comparison operator from the current token.
    bool readComparisonOp(uint32& op)
    {
        switch (m_current.type) {
        case TokenType::OpEq: op = ED2K_SEARCH_OP_EQUAL; return true;
        case TokenType::OpGt: op = ED2K_SEARCH_OP_GREATER; return true;
        case TokenType::OpLt: op = ED2K_SEARCH_OP_LESS; return true;
        case TokenType::OpGe: op = ED2K_SEARCH_OP_GREATER_EQUAL; return true;
        case TokenType::OpLe: op = ED2K_SEARCH_OP_LESS_EQUAL; return true;
        case TokenType::OpNe: op = ED2K_SEARCH_OP_NOTEQUAL; return true;
        default: return false;
        }
    }

    /// Scan a number in SIZE context (B/K/M/G suffix, default MB).
    bool scanSizeNumber(uint64& result)
    {
        skipSpaces();
        if (m_pos >= m_end || !std::isdigit(static_cast<unsigned char>(*m_pos))) {
            return false;
        }

        char* endptr = nullptr;
        double val = std::strtod(m_pos, &endptr);
        m_pos = endptr;

        if (m_pos < m_end) {
            switch (*m_pos) {
            case 'B': case 'b': ++m_pos; break;
            case 'K': case 'k': val *= 1024; ++m_pos; break;
            case 'M': case 'm': val *= 1024 * 1024; ++m_pos; break;
            case 'G': case 'g': val *= 1024.0 * 1024.0 * 1024.0; ++m_pos; break;
            default: val *= 1024 * 1024; break; // default MB
            }
        } else {
            val *= 1024 * 1024; // default MB
        }

        result = static_cast<uint64>(val + 0.5);
        return true;
    }

    /// Scan a number in NUMBER context (k/m/g decimal multiplier).
    bool scanPlainNumber(uint64& result)
    {
        skipSpaces();
        if (m_pos >= m_end || !std::isdigit(static_cast<unsigned char>(*m_pos))) {
            return false;
        }

        char* endptr = nullptr;
        double val = std::strtod(m_pos, &endptr);
        m_pos = endptr;

        if (m_pos < m_end) {
            switch (*m_pos) {
            case 'k': val *= 1000; ++m_pos; break;
            case 'm': val *= 1000000; ++m_pos; break;
            case 'g': val *= 1000000000; ++m_pos; break;
            default: break;
            }
        }

        result = static_cast<uint64>(val + 0.5);
        return true;
    }

    /// Scan a number in LENGTH context (s/m/h suffix, or m:s / h:m:s format).
    bool scanLengthNumber(uint64& result)
    {
        skipSpaces();
        if (m_pos >= m_end) {
            return false;
        }

        // Try h:m:s or m:s colon-separated format
        const char* p = m_pos;
        while (p < m_end && std::isdigit(static_cast<unsigned char>(*p)))
            ++p;

        if (p > m_pos && p < m_end && *p == ':') {
            // Looks like a time format
            unsigned int v1 = 0;
            for (const char* d = m_pos; d < p; ++d)
                v1 = v1 * 10 + static_cast<unsigned>(*d - '0');

            const char* p2 = p + 1;
            const char* p2start = p2;
            while (p2 < m_end && std::isdigit(static_cast<unsigned char>(*p2)))
                ++p2;

            if (p2 > p2start) {
                unsigned int v2 = 0;
                for (const char* d = p2start; d < p2; ++d)
                    v2 = v2 * 10 + static_cast<unsigned>(*d - '0');

                if (p2 < m_end && *p2 == ':') {
                    // h:m:s
                    const char* p3 = p2 + 1;
                    const char* p3start = p3;
                    while (p3 < m_end && std::isdigit(static_cast<unsigned char>(*p3)))
                        ++p3;
                    if (p3 > p3start) {
                        unsigned int v3 = 0;
                        for (const char* d = p3start; d < p3; ++d)
                            v3 = v3 * 10 + static_cast<unsigned>(*d - '0');
                        m_pos = p3;
                        result = v3 + v2 * 60 + v1 * 3600;
                        return true;
                    }
                }

                // m:s
                m_pos = p2;
                result = v2 + v1 * 60;
                return true;
            }
        }

        // Regular number with optional s/m/h suffix
        if (!std::isdigit(static_cast<unsigned char>(*m_pos))) {
            return false;
        }

        char* endptr = nullptr;
        double val = std::strtod(m_pos, &endptr);
        m_pos = endptr;

        if (m_pos < m_end) {
            switch (*m_pos) {
            case 's': ++m_pos; break;
            case 'm': val *= 60; ++m_pos; break;
            case 'h': val *= 3600; ++m_pos; break;
            default: break;
            }
        }

        result = static_cast<uint64>(val + 0.5);
        return true;
    }

    /// Scan a type value after @type= (audio, video, image, document, program, archive, iso/cd).
    bool scanTypeValue(QByteArray& result)
    {
        skipSpaces();
        const char* start = m_pos;
        while (m_pos < m_end && std::isalpha(static_cast<unsigned char>(*m_pos)))
            ++m_pos;

        int len = static_cast<int>(m_pos - start);
        if (len == 0) {
            return false;
        }

        if (prefixMatch(start, len, "audio", 3))
            result = QByteArray(ED2KFTSTR_AUDIO);
        else if (prefixMatch(start, len, "video", 3))
            result = QByteArray(ED2KFTSTR_VIDEO);
        else if (prefixMatch(start, len, "image", 3)
                 || prefixMatch(start, len, "img", 3))
            result = QByteArray(ED2KFTSTR_IMAGE);
        else if (prefixMatch(start, len, "document", 3))
            result = QByteArray(ED2KFTSTR_DOCUMENT);
        else if (prefixMatch(start, len, "program", 3))
            result = QByteArray(ED2KFTSTR_PROGRAM);
        else if (prefixMatch(start, len, "archive", 3))
            result = QByteArray(ED2KFTSTR_ARCHIVE);
        else if (prefixMatch(start, len, "iso", 3)
                 || prefixMatch(start, len, "cd", 2))
            result = QByteArray(ED2KFTSTR_CDIMAGE);
        else
            return false;

        return true;
    }

    /// Scan a keyword/string value in STRING context (after @ext=, @codec=, etc.).
    bool scanStringValue(QByteArray& result)
    {
        skipSpaces();

        if (m_pos < m_end && *m_pos == '"') {
            Token tok = scanQuotedString(true);
            if (tok.type == TokenType::Error)
                return false;
            result = tok.str;
            return true;
        }

        const char* start = m_pos;
        while (m_pos < m_end && isKeywordChar(*m_pos))
            ++m_pos;

        int len = static_cast<int>(m_pos - start);
        if (len == 0) {
            return false;
        }

        result = QByteArray(start, len);
        return true;
    }

    void advance() { m_current = scanToken(); }

    void addError(const QString& msg) { m_errors.append(msg); }

    /// MFC IDS_SEARCH_ATTRERR. Only the first error is shown, so a more
    /// specific one already in the list wins.
    void addAttrError(const QString& attrName)
    {
        if (m_errors.isEmpty())
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Syntax error in '%1' search attribute").arg(attrName));
    }

    // -----------------------------------------------------------------------
    // Parser — recursive descent
    //
    // Grammar (precedence lowest → highest):
    //   and_expr:  or_expr ((AND | implicit) or_expr)*
    //   or_expr:   not_expr (OR not_expr)*
    //   not_expr:  primary (NOT primary)*
    //   primary:   attribute | '(' and_expr ')'
    // -----------------------------------------------------------------------

    /// Check if the current token can start a primary expression.
    bool canStartPrimary() const
    {
        switch (m_current.type) {
        case TokenType::String:
        case TokenType::ED2KLink:
        case TokenType::AtSize:
        case TokenType::AtType:
        case TokenType::AtExt:
        case TokenType::AtSources:
        case TokenType::AtComplete:
        case TokenType::AtBitrate:
        case TokenType::AtLength:
        case TokenType::AtCodec:
        case TokenType::AtRating:
        case TokenType::AtTitle:
        case TokenType::AtAlbum:
        case TokenType::AtArtist:
        case TokenType::LParen:
            return true;
        default:
            return false;
        }
    }

    /// and_expr: or_expr ((AND | implicit) or_expr)*
    /// AND has lowest precedence. Implicit AND = juxtaposed terms.
    SearchExpr parseAndExpr()
    {
        SearchExpr result = parseOrExpr();
        if (!m_errors.isEmpty()) return result;

        while (true) {
            bool explicitAnd = (m_current.type == TokenType::And);
            if (explicitAnd) {
                advance();
                if (!canStartPrimary()) {
                    addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing right side for AND operator"));
                    return result;
                }
            } else if (!canStartPrimary()) {
                break;
            }

            SearchExpr right = parseOrExpr();
            if (!m_errors.isEmpty()) return result;

            SearchExpr combined;
            combined.add(SearchOperator::And);
            combined.add(result);
            combined.add(right);
            result = std::move(combined);
        }

        return result;
    }

    /// or_expr: not_expr (OR not_expr)*
    SearchExpr parseOrExpr()
    {
        SearchExpr result = parseNotExpr();
        if (!m_errors.isEmpty()) return result;

        while (m_current.type == TokenType::Or) {
            advance();
            if (!canStartPrimary()) {
                addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing right side for OR operator"));
                return result;
            }
            SearchExpr right = parseNotExpr();
            if (!m_errors.isEmpty()) return result;

            SearchExpr combined;
            combined.add(SearchOperator::Or);
            combined.add(result);
            combined.add(right);
            result = std::move(combined);
        }

        return result;
    }

    /// not_expr: primary (NOT primary)*
    SearchExpr parseNotExpr()
    {
        SearchExpr result = parsePrimary();
        if (!m_errors.isEmpty()) return result;

        while (m_current.type == TokenType::Not) {
            advance();
            if (!canStartPrimary()) {
                addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing right side for NOT operator"));
                return result;
            }
            SearchExpr right = parsePrimary();
            if (!m_errors.isEmpty()) return result;

            SearchExpr combined;
            combined.add(SearchOperator::Not);
            combined.add(result);
            combined.add(right);
            result = std::move(combined);
        }

        return result;
    }

    /// primary: attribute | '(' and_expr ')'
    SearchExpr parsePrimary()
    {
        if (m_current.type == TokenType::LParen) {
            advance();
            if (m_current.type == TokenType::RParen || m_current.type == TokenType::Eof) {
                addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing expression for '(' ')'"));
                return {};
            }
            SearchExpr result = parseAndExpr();
            if (!m_errors.isEmpty()) return result;

            if (m_current.type != TokenType::RParen) {
                addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing closing ')'"));
                return result;
            }
            advance();
            return result;
        }

        return parseAttributeExpr();
    }

    /// Parse a single attribute: keyword, filter, or ed2k link.
    SearchExpr parseAttributeExpr()
    {
        switch (m_current.type) {
        case TokenType::String: {
            SearchExpr expr(SearchAttr(m_current.str));
            advance();
            return expr;
        }

        case TokenType::ED2KLink: {
            SearchExpr expr(SearchAttr(m_current.str));
            advance();
            return expr;
        }

        // -- Numeric attribute filters --

        case TokenType::AtSize:     return parseNumericAttr(FT_FILESIZE, QStringLiteral("@size"), true);
        case TokenType::AtSources:  return parseNumericAttr(FT_SOURCES, QStringLiteral("@sources"), false);
        case TokenType::AtComplete: return parseNumericAttr(FT_COMPLETE_SOURCES, QStringLiteral("@complete"), false);
        case TokenType::AtRating:   return parseNumericAttr(FT_FILERATING, QStringLiteral("@rating"), false);
        case TokenType::AtBitrate:  return parseNumericAttr(FT_MEDIA_BITRATE, QStringLiteral("@bitrate"), false);
        case TokenType::AtLength:   return parseLengthAttr();

        // -- Type filter --

        case TokenType::AtType: {
            advance(); // past @type
            if (m_current.type != TokenType::OpEq) {
                addAttrError(QStringLiteral("@type"));
                return {};
            }
            // m_pos is now past the = sign
            QByteArray typeVal;
            if (!scanTypeValue(typeVal)) {
                addAttrError(QStringLiteral("@type"));
                return {};
            }
            m_current = scanToken();
            return SearchExpr(SearchAttr(FT_FILETYPE, typeVal));
        }

        // -- String attribute filters --

        case TokenType::AtExt:    return parseStringAttr(FT_FILEFORMAT, QStringLiteral("@ext"));
        case TokenType::AtCodec:  return parseStringAttr(FT_MEDIA_CODEC, QStringLiteral("@codec"));
        case TokenType::AtTitle:  return parseStringAttr(FT_MEDIA_TITLE, QStringLiteral("@title"));
        case TokenType::AtAlbum:  return parseStringAttr(FT_MEDIA_ALBUM, QStringLiteral("@album"));
        case TokenType::AtArtist: return parseStringAttr(FT_MEDIA_ARTIST, QStringLiteral("@artist"));

        case TokenType::Error:
            return {};   // scanner already said why

        case TokenType::Not:
            // "-1080p" alone: NOT removes matches, it needs a term to remove them from
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing left side for NOT operator"));
            return {};

        case TokenType::And:
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing left side for AND operator"));
            return {};

        case TokenType::Or:
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Missing left side for OR operator"));
            return {};

        default:
            addError(QCoreApplication::translate("eMule::SearchExprParser", "Failed to parse search expression"));
            return {};
        }
    }

    /// Parse a numeric attribute: @attr OP NUMBER
    SearchExpr parseNumericAttr(int tag, const QString& attrName, bool isSizeContext)
    {
        advance(); // past attribute token
        uint32 op = 0;
        if (!readComparisonOp(op)) {
            addAttrError(attrName);
            return {};
        }
        // m_pos is past the operator (advance was already called by scanToken for the op)

        uint64 num = 0;
        bool ok = isSizeContext ? scanSizeNumber(num) : scanPlainNumber(num);
        if (!ok) {
            addAttrError(attrName);
            return {};
        }

        m_current = scanToken();
        return SearchExpr(SearchAttr(tag, op, num));
    }

    /// Parse @length OP VALUE (special: supports s/m/h suffix and h:m:s format)
    SearchExpr parseLengthAttr()
    {
        advance(); // past @length
        uint32 op = 0;
        if (!readComparisonOp(op)) {
            addAttrError(QStringLiteral("@length"));
            return {};
        }

        uint64 num = 0;
        if (!scanLengthNumber(num)) {
            addAttrError(QStringLiteral("@length"));
            return {};
        }

        m_current = scanToken();
        return SearchExpr(SearchAttr(FT_MEDIA_LENGTH, op, num));
    }

    /// Parse a string attribute: @attr = STRING
    SearchExpr parseStringAttr(int tag, const QString& attrName)
    {
        advance(); // past attribute token
        if (m_current.type != TokenType::OpEq) {
            addAttrError(attrName);
            return {};
        }
        // m_pos is past the = sign

        QByteArray strVal;
        if (!scanStringValue(strVal)) {
            addAttrError(attrName);
            return {};
        }

        m_current = scanToken();
        return SearchExpr(SearchAttr(tag, strVal));
    }

    // -----------------------------------------------------------------------
    // State
    // -----------------------------------------------------------------------

    QByteArray m_utf8;
    const char* m_pos = nullptr;
    const char* m_end = nullptr;
    bool m_keepQuotedStrings = false;
    QStringList m_errors;
    Token m_current;
};

} // anonymous namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

ParseResult parseSearchExpression(const QString& input, bool keepQuotedStrings)
{
    Parser parser;
    return parser.parse(input, keepQuotedStrings);
}

namespace {

[[nodiscard]] bool isOperatorAttr(const SearchAttr& a)
{
    return a.m_str == QByteArray(kSearchOpTokenAnd)
        || a.m_str == QByteArray(kSearchOpTokenOr)
        || a.m_str == QByteArray(kSearchOpTokenNot);
}

/// Walk one prefix-notation subtree from @p i. @p required: every match must
/// hold this subtree. Filename terms land in @p required or @p optional.
void collectFilenameTerms(const std::vector<SearchAttr>& expr, size_t& i, bool required,
                          QStringList& requiredTerms, QStringList& optionalTerms)
{
    if (i >= expr.size())
        return;
    const SearchAttr& a = expr[i++];
    if (a.m_str == QByteArray(kSearchOpTokenAnd)) {
        collectFilenameTerms(expr, i, required, requiredTerms, optionalTerms);
        collectFilenameTerms(expr, i, required, requiredTerms, optionalTerms);
    } else if (a.m_str == QByteArray(kSearchOpTokenOr)) {
        collectFilenameTerms(expr, i, false, requiredTerms, optionalTerms);
        collectFilenameTerms(expr, i, false, requiredTerms, optionalTerms);
    } else if (a.m_str == QByteArray(kSearchOpTokenNot)) {
        collectFilenameTerms(expr, i, required, requiredTerms, optionalTerms);
        collectFilenameTerms(expr, i, false, requiredTerms, optionalTerms);
    } else if (a.m_tag == FT_FILENAME) {
        (required ? requiredTerms : optionalTerms).append(QString::fromUtf8(a.m_str));
    }
}

struct FilenameTerms {
    QStringList required;
    QStringList optional;
};

[[nodiscard]] FilenameTerms filenameTerms(const QString& expression)
{
    FilenameTerms terms;
    const ParseResult parsed = parseSearchExpression(expression);
    if (!parsed.success())
        return terms;
    size_t i = 0;
    collectFilenameTerms(parsed.expr.m_expr, i, true, terms.required, terms.optional);
    return terms;
}

/// Append @p attr to @p expr, AND-combining it with whatever is already there.
/// The expression is in prefix notation, so the operator goes at the front —
/// mirrors MFC's AddAndAttr (SearchResultsWnd.cpp:1150-1162).
void addAndAttr(SearchExpr& expr, const SearchAttr& attr)
{
    SearchExpr combined;
    if (!expr.m_expr.empty())
        combined.add(SearchOperator::And);
    combined.add(attr);
    combined.add(expr);
    expr = std::move(combined);
}

} // anonymous namespace

QString kadKeywordSource(const QString& expression)
{
    return filenameTerms(expression).required.join(u' ');
}

QString fileNameSearchExpression(const QString& fileName, const QString& keyword)
{
    // a term the parser would split or read as an @attribute
    const auto unsafe = [](const QString& w) {
        return w.startsWith(u'@') || w.contains(u'=') || w.contains(u' ');
    };
    const QString wanted = kad::kadTagStrToLower(keyword.trimmed());
    std::vector<QString> words;
    kad::getWords(kad::kadTagStrToLower(fileName), words);
    QStringList terms;
    if (!wanted.isEmpty() && !unsafe(wanted))
        terms.append(wanted);
    for (const QString& w : words) {
        if (terms.size() >= kMaxSearchOperators)
            break;
        if (!unsafe(w) && !terms.contains(w))
            terms.append(w);
    }
    return terms.join(u' ');
}

bool kadKeywordOnlyInOr(const QString& expression)
{
    const FilenameTerms terms = filenameTerms(expression);
    return terms.required.isEmpty() && !terms.optional.isEmpty();
}

QString searchExpressionError(const QString& expression, SearchType type)
{
    if (const ParseResult parsed = parseSearchExpression(expression); !parsed.success())
        return parsed.errors.constFirst();
    // MFC IDS_SEARCH_BADOPERATORCOMBINATION (SearchResultsWnd.cpp:774-780)
    if (type == SearchType::Kademlia && kadKeywordOnlyInOr(expression))
        return QCoreApplication::translate("eMule::SearchExprParser",
            "You cannot use the first keyword with an OR operator when searching on Kad!\n\n"
            "For example \"Keyword1 OR Keyword2\" is not possible. Try \"Keyword1 AND "
            "(Keyword2 OR Keyword3)\" or do multiple searches instead.");
    // MFC refuses it too: ':' is in g_aszInvKadKeywordChars
    if (type == SearchType::Kademlia && hasEd2kHashTerm(expression))
        return QCoreApplication::translate("eMule::SearchExprParser",
            "Kad cannot search for a file hash (ed2k::<hash>). Use a server search instead.");
    if (type == SearchType::Kademlia) {
        std::vector<QString> words;
        kad::getWords(kad::kadTagStrToLower(kadKeywordSource(expression)), words);
        if (words.empty())
            return kadKeywordTooShortError();
    }
    return {};
}

bool hasEd2kHashTerm(const QString& expression)
{
    static const QRegularExpression hashTerm(QStringLiteral("^ed2k::[0-9a-f]{32}$"),
                                             QRegularExpression::CaseInsensitiveOption);
    const FilenameTerms terms = filenameTerms(expression);
    const auto isHash = [](const QString& t) { return hashTerm.match(t).hasMatch(); };
    return std::ranges::any_of(terms.required, isHash) || std::ranges::any_of(terms.optional, isHash);
}

QString kadKeywordTooShortError()
{
    return QCoreApplication::translate("eMule::SearchExprParser",
        "Keyword too short.\n\nThe keyword(s) used in a Kad search expression must have a "
        "minimum length of 3 characters.");
}

QByteArray buildSearchTermsPayload(const SearchParams& params, const QString& kadKeyword,
                                   bool supports64Bit, bool* uses64Bit)
{
    const bool forKad = !kadKeyword.isEmpty();
    if (uses64Bit)
        *uses64Bit = false;

    // Quoted strings keep their quotes for servers and Kad alike (MFC
    // GetSearchPacket LexInit(.., true)): the receiver matches them as a phrase.
    ParseResult parsed = parseSearchExpression(params.expression, true);
    if (!parsed.success())
        return {};

    SearchExpr expr;

    if (forKad) {
        // Classify the parsed expression the way MFC's ParsedSearchExpression
        // does (SearchResultsWnd.cpp:825-870).
        int opCount = 0;
        int opAnd = 0;
        int nonDefaultTags = 0;
        for (const auto& a : parsed.expr.m_expr) {
            if (isOperatorAttr(a)) {
                ++opCount;
                if (a.m_str == QByteArray(kSearchOpTokenAnd))
                    ++opAnd;
            } else if (a.m_tag != FT_FILENAME) {
                ++nonDefaultTags;
            }
        }

        const QByteArray keywordUtf8 = kadKeyword.toUtf8();
        if (opAnd > 0 && opAnd == opCount && nonDefaultTags == 0) {
            // Pure AND-chain of filename terms: collapse into one space-joined
            // string term, minus the keyword the target hash already covers.
            // The receiver re-tokenizes it and requires every word to match.
            QByteArray joined;
            for (const auto& a : parsed.expr.m_expr) {
                if (isOperatorAttr(a))
                    continue;
                if (a.m_str.toLower() == keywordUtf8.toLower())
                    continue;
                if (!joined.isEmpty())
                    joined += ' ';
                joined += a.m_str;
            }
            if (!joined.isEmpty())
                expr.add(SearchAttr(joined));
        } else if (parsed.expr.m_expr.size() == 1
                   && parsed.expr.m_expr[0].m_tag == FT_FILENAME
                   && parsed.expr.m_expr[0].m_str.toLower() == keywordUtf8.toLower()) {
            // Expression is just the keyword — nothing left to send.
        } else {
            expr.add(parsed.expr);
        }
    } else {
        expr.add(parsed.expr);
    }

    // a typed @complete as well: Kad entries carry FT_SOURCES only (see below)
    if (forKad) {
        for (SearchAttr& attr : expr.m_expr) {
            if (attr.m_tag == FT_COMPLETE_SOURCES)
                attr.m_tag = FT_SOURCES;
        }
    }

    // Filters, AND-chained on top. Order matches MFC GetSearchPacket:1030-1065.
    SearchExpr filters;
    if (!params.extension.isEmpty())
        addAndAttr(filters, SearchAttr(FT_FILEFORMAT, params.extension.toUtf8()));
    // Kad publishers send no FT_COMPLETE_SOURCES: their FT_SOURCES is the complete count
    // (preparePacketForTags). MFC disables the option for Kad (SearchParamsWnd.cpp:503).
    const uint32 minSources = forKad ? std::max(params.availability, params.completeSources) : params.availability;
    if (minSources > 0)
        addAndAttr(filters, SearchAttr(FT_SOURCES, ED2K_SEARCH_OP_GREATER_EQUAL, minSources));
    if (params.maxSize > 0)
        addAndAttr(filters, SearchAttr(FT_FILESIZE, ED2K_SEARCH_OP_LESS_EQUAL, params.maxSize));
    if (params.minSize > 0)
        addAndAttr(filters, SearchAttr(FT_FILESIZE, ED2K_SEARCH_OP_GREATER_EQUAL, params.minSize));
    // Archives and CD images are published and searched as "Pro" (MFC :968-975).
    if (!params.fileType.isEmpty())
        addAndAttr(filters, SearchAttr(FT_FILETYPE, ed2kFileTypeSearchTerm(params.fileType).toUtf8()));
    if (params.completeSources > 0 && !forKad)
        addAndAttr(filters, SearchAttr(FT_COMPLETE_SOURCES, ED2K_SEARCH_OP_GREATER_EQUAL, params.completeSources));
    if (params.minBitrate > 0)
        addAndAttr(filters, SearchAttr(FT_MEDIA_BITRATE, ED2K_SEARCH_OP_GREATER_EQUAL, params.minBitrate));
    if (params.minLength > 0)
        addAndAttr(filters, SearchAttr(FT_MEDIA_LENGTH, ED2K_SEARCH_OP_GREATER_EQUAL, params.minLength));
    if (!params.codec.isEmpty())
        addAndAttr(filters, SearchAttr(FT_MEDIA_CODEC, params.codec.toUtf8()));
    if (!params.title.isEmpty())
        addAndAttr(filters, SearchAttr(FT_MEDIA_TITLE, params.title.toUtf8()));
    if (!params.album.isEmpty())
        addAndAttr(filters, SearchAttr(FT_MEDIA_ALBUM, params.album.toUtf8()));
    if (!params.artist.isEmpty())
        addAndAttr(filters, SearchAttr(FT_MEDIA_ARTIST, params.artist.toUtf8()));

    if (!filters.m_expr.empty()) {
        SearchExpr combined;
        if (!expr.m_expr.empty())
            combined.add(SearchOperator::And);
        combined.add(expr);
        combined.add(filters);
        expr = std::move(combined);
    }

    if (expr.m_expr.empty())
        return {};
    // A value above 4 GiB - 1 is written as a 64-bit term, which only some targets
    // read; for the others it is clamped (MFC SearchResultsWnd.cpp:902-943). Covers
    // the filters and any inline @size term alike.
    for (SearchAttr& a : expr.m_expr) {
        if (a.m_num <= UINT32_MAX)
            continue;
        if (!supports64Bit)
            a.m_num = UINT32_MAX;
        else if (uses64Bit)
            *uses64Bit = true;
    }
    return expr.toBytes();
}

// ---------------------------------------------------------------------------
// buildGlobalSearchPacket
// ---------------------------------------------------------------------------

std::unique_ptr<Packet> buildGlobalSearchPacket(const Server& server,
                                                const QByteArray& searchTerms,
                                                bool is64BitSearch,
                                                bool declineMeta)
{
    const bool extGetFiles = (server.udpFlags() & SrvUdpFlag::ExtGetFiles) != 0;
    const bool largeFiles  = server.supportsLargeFilesUDP();

    // OP_GLOBSEARCHREQ3: server supports large files AND extended get-files. Prepend a
    // CT_SERVER_UDPSEARCH_FLAGS tag advertising our new-tags/large-files capability,
    // then the search tree. MFC: CSearchResultsWnd::OnTimer (SearchResultsWnd.cpp:273).
    // eNode reads one of its two meta bits: rows wanted, or none at all.
    if (largeFiles && extGetFiles) {
        SafeMemFile data;
        data.writeUInt32(1);   // tag count
        const uint32 metaBit = declineMeta ? SRVCAP_UDP_NO_META : SRVCAP_UDP_META_SEARCH;
        Tag(static_cast<uint8>(CT_SERVER_UDPSEARCH_FLAGS),
            static_cast<uint32>(SRVCAP_UDP_NEWTAGS_LARGEFILES | metaBit))
            .writeNewEd2kTag(data);
        const QByteArray prefix = data.buffer();

        auto packet = std::make_unique<Packet>(
            OP_GLOBSEARCHREQ3,
            static_cast<uint32>(prefix.size() + searchTerms.size()));
        packet->prot = OP_EDONKEYPROT;
        std::memcpy(packet->pBuffer, prefix.constData(),
                    static_cast<size_t>(prefix.size()));
        std::memcpy(packet->pBuffer + prefix.size(), searchTerms.constData(),
                    static_cast<size_t>(searchTerms.size()));
        return packet;
    }

    // A 64-bit (>4 GiB) search needs large-file UDP support; skip the server
    // otherwise — the reference's `!m_b64BitSearchPacket || SupportsLargeFilesUDP()`
    // guard (SearchResultsWnd.cpp:284/294).
    if (is64BitSearch && !largeFiles)
        return nullptr;

    // OP_GLOBSEARCHREQ2 for extended-get-files servers, else the legacy opcode.
    const uint8 opcode = extGetFiles ? OP_GLOBSEARCHREQ2 : OP_GLOBSEARCHREQ;
    auto packet = std::make_unique<Packet>(
        opcode, static_cast<uint32>(searchTerms.size()));
    packet->prot = OP_EDONKEYPROT;
    std::memcpy(packet->pBuffer, searchTerms.constData(),
                static_cast<size_t>(searchTerms.size()));
    return packet;
}

} // namespace eMule
