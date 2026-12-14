#pragma once

/// @file SearchExprParser.h
/// @brief Search expression parser — replaces MFC Bison/Yacc Parser.y + Scanner.l.
///
/// Hand-written recursive descent parser that converts user-entered search query
/// strings into SearchExpr (prefix-notation) expressions for ED2K/Kad searches.
///
/// Supports:
///   - Implicit AND: "a b" → AND(a, b)
///   - Explicit operators: AND, OR, NOT
///   - Parenthesized grouping: "(a OR b) AND c"
///   - Attribute filters: @size>10M, @type=audio, @ext=mp3, etc.
///   - Quoted strings: "exact phrase"
///   - Dash prefix for NOT: "a -b" → a NOT b
///   - ED2K file links
///
/// Operator precedence (lowest to highest): AND < OR < NOT
/// This matches the original eMule grammar where OR binds tighter than AND.

#include "search/SearchExpr.h"
#include "search/SearchParams.h"

#include <QStringList>

#include <memory>

namespace eMule {

class Packet;
class Server;

// ---------------------------------------------------------------------------
// ParseResult — output from the search expression parser
// ---------------------------------------------------------------------------

struct ParseResult {
    SearchExpr expr;
    QStringList errors;

    /// True if parsing succeeded without errors.
    [[nodiscard]] bool success() const { return errors.isEmpty(); }
};

// ---------------------------------------------------------------------------
// parseSearchExpression — parse a user-entered search string
// ---------------------------------------------------------------------------

/// Parse a user-entered search expression string into a SearchExpr (prefix notation).
///
/// The resulting SearchExpr stores elements in prefix (Polish) notation:
///   OPERATOR, LEFT_SUBTREE, RIGHT_SUBTREE
/// matching the original eMule Parser.y output format consumed by the
/// ED2K/Kad packet builder.
///
/// @param input The search expression entered by the user.
/// @param keepQuotedStrings If true, preserve literal quote marks around quoted
///                          strings (needed for Kad keyword searches).
/// @return ParseResult with the expression and any errors.
[[nodiscard]] ParseResult parseSearchExpression(const QString& input,
                                                 bool keepQuotedStrings = false);

// ---------------------------------------------------------------------------
// kadKeywordSource — the part of an expression a Kad keyword may come from
// ---------------------------------------------------------------------------

/// The filename terms of @p expression that every match must contain, in input
/// order and space-joined: both sides of AND, the left side of NOT. A NOT's right
/// side and both OR branches are left out — a file indexed under one of those
/// words may fail the expression, so it cannot be the Kad target. "movie -1080p"
/// gives "movie", "@size>100 movie" gives "movie", "a OR b" gives nothing.
/// Empty when the expression does not parse.
[[nodiscard]] QString kadKeywordSource(const QString& expression);

/// A search for the file called @p fileName: its Kad words (kad::getWords: no extension, no
/// short words), lower case and space-joined, at most 10. None can be read as an operator or
/// @attribute, so "A - B (2021).mkv" does not become "A NOT B". Words keep the Kad split: the
/// result filter compares whole words. @p keyword is always one of them. Empty: no word.
[[nodiscard]] QString fileNameSearchExpression(const QString& fileName, const QString& keyword = {});

/// True when @p expression has filename terms, all of them under an OR, so no
/// word is left to be the Kad keyword (MFC IDS_SEARCH_BADOPERATORCOMBINATION).
[[nodiscard]] bool kadKeywordOnlyInOr(const QString& expression);

/// Why @p expression cannot be searched on @p type, translated, or empty: the
/// parser's first error, or for Kad an expression whose words are all under OR
/// or that has no keyword of 3 bytes or more.
/// Checked by the GUI before sending (as MFC does) and again by the daemon.
[[nodiscard]] QString searchExpressionError(const QString& expression, SearchType type);

/// True when @p expression holds a file-hash term (`ed2k::<32 hex>`, also what a
/// pasted ed2k:// file link becomes). Only servers answer those: Kad has no
/// hash keyword, so Automatic sends such a search to the server.
[[nodiscard]] bool hasEd2kHashTerm(const QString& expression);

/// MFC IDS_KAD_SEARCH_KEYWORD_TOO_SHORT, translated.
[[nodiscard]] QString kadKeywordTooShortError();

// ---------------------------------------------------------------------------
// buildSearchTermsPayload — full search payload (expression + filters)
// ---------------------------------------------------------------------------

/// Build the binary search-terms payload for @p params: the parsed boolean
/// expression AND-combined with every active filter (type, size, availability,
/// extension, complete sources, media tags).
///
/// This is the port of MFC `GetSearchPacket` (srchybrid/SearchResultsWnd.cpp:965),
/// which official eMule uses for both the ED2K server search packet and the Kad
/// KADEMLIA2_SEARCH_KEY_REQ search-terms blob — the wire format is the same.
///
/// @param kadKeyword When non-empty, the search is a Kad search indexed under
///        this keyword. The keyword is then dropped from the filename terms
///        (the target hash already encodes it) and, when the expression is a
///        plain AND-chain of filename terms, the remaining terms are collapsed
///        into a single space-joined string term — matching official's layout,
///        which the receiving node re-tokenizes and ANDs.
/// @return Encoded payload, empty if the expression fails to parse or there is
///         nothing left to send.
/// @param supports64Bit False clamps a size above 4 GiB - 1 to that, for a target
///        that cannot read a 64-bit term (MFC SearchResultsWnd.cpp:902-943).
/// @param uses64Bit Set to whether a 64-bit term went in.
[[nodiscard]] QByteArray buildSearchTermsPayload(const SearchParams& params,
                                                 const QString& kadKeyword = {},
                                                 bool supports64Bit = true,
                                                 bool* uses64Bit = nullptr);

// ---------------------------------------------------------------------------
// buildGlobalSearchPacket — server-UDP global-search packet with opcode selection
// ---------------------------------------------------------------------------

/// Build the server-UDP global-search packet for @p server, selecting the opcode
/// from the server's UDP flags — port of MFC CSearchResultsWnd::OnTimer
/// (srchybrid/SearchResultsWnd.cpp:267-303):
///   - large-files + ext-get-files → OP_GLOBSEARCHREQ3 (prepends a
///     CT_SERVER_UDPSEARCH_FLAGS = SRVCAP_UDP_NEWTAGS_LARGEFILES tag)
///   - ext-get-files                → OP_GLOBSEARCHREQ2
///   - otherwise                    → legacy OP_GLOBSEARCHREQ
///
/// @param searchTerms The encoded search tree (e.g. from SearchExpr::toBytes()).
/// @param is64BitSearch True when the search carries a >4 GiB size condition; such
///        a request is skipped (returns nullptr) for servers without large-file
///        UDP support, matching the reference's b64BitSearchPacket guard.
/// @param declineMeta True asks an eNode server for no catalogue rows
///        (SRVCAP_UDP_NO_META instead of SRVCAP_UDP_META_SEARCH): enough servers of
///        this sweep already sent them. Only OP_GLOBSEARCHREQ3 carries the flag.
/// @return The packet (prot = OP_EDONKEYPROT), or nullptr if the server must be
///         skipped. Obfuscation/obf-port are applied later by UDPSocket::sendPacket
///         when the server has a UDP key and advertises UDP obfuscation.
[[nodiscard]] std::unique_ptr<Packet> buildGlobalSearchPacket(const Server& server,
                                                              const QByteArray& searchTerms,
                                                              bool is64BitSearch,
                                                              bool declineMeta = false);

} // namespace eMule
