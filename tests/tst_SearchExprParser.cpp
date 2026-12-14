/// @file tst_SearchExprParser.cpp
/// @brief Tests for search/SearchExprParser — search expression parsing.
///
/// Verifies the hand-written recursive descent parser that replaces the
/// original Bison/Yacc Parser.y + Flex Scanner.l implementation.

#include "TestHelpers.h"
#include "search/SearchExprParser.h"
#include "search/SearchExpr.h"
#include "net/Packet.h"
#include "server/Server.h"
#include "utils/Opcodes.h"
#include "protocol/Tag.h"
#include "utils/SafeFile.h"

#include <QTest>

using namespace eMule;

class tst_SearchExprParser : public QObject {
    Q_OBJECT

private slots:
    // --- File name as a search ---
    void fileName_isPlainWords();

    // --- Basic keywords ---
    void empty_input();
    void single_keyword();
    void related_search_is_one_keyword();
    void two_keywords_implicitAnd();
    void three_keywords_implicitAnd();
    void explicit_and();
    void explicit_or();
    void explicit_not();

    // --- Operator precedence ---
    void or_binds_tighter_than_and();
    void not_binds_tighter_than_or();
    void mixed_and_or_not();

    // --- Dash prefix NOT ---
    void dash_not();
    void dash_not_with_keyword_before();
    void dash_not_chained();
    void dash_inside_keyword_is_part_of_it();
    void dash_not_quoted_phrase();
    void guideExamples_parse();

    // --- Parentheses ---
    void simple_parens();
    void nested_parens();
    void parens_override_precedence();

    // --- Quoted strings ---
    void quoted_string();
    void quoted_string_with_escape();
    void quoted_string_keepQuoted();
    void empty_quoted_string_skipped();

    // --- Attribute filters: @size ---
    void size_greater();
    void size_equal_megabytes();
    void size_with_bytes_suffix();
    void size_with_kilobytes_suffix();
    void size_with_gigabytes_suffix();
    void size_default_megabytes();

    // --- Attribute filters: @type ---
    void type_audio();
    void type_video();
    void type_image();
    void type_document();
    void type_program();
    void type_archive();
    void type_iso();
    void type_abbreviation();

    // --- Attribute filters: other ---
    void ext_filter();
    void sources_filter();
    void complete_filter();
    void rating_filter();
    void bitrate_filter();
    void codec_filter();
    void title_filter();
    void album_filter();
    void artist_filter();

    // --- Attribute filter: @length ---
    void length_seconds();
    void length_minutes();
    void length_hours();
    void length_colon_ms();
    void length_colon_hms();

    // --- Attribute abbreviations ---
    void attr_abbreviation_3chars();

    // --- Comparison operators ---
    void all_comparison_operators();

    // --- Complex expressions ---
    void ed2kPayload_carriesTheFilters();
    void ed2kPayload_sizeAbove4GiB_data();
    void ed2kPayload_sizeAbove4GiB();
    void payload_archivesAreSearchedAsPro();
    void ed2kPayload_keepsQuotedPhrase();
    void keyword_with_size_filter();
    void keyword_with_multiple_filters();

    // --- Error cases ---
    void error_unclosed_paren();
    void error_unknown_attribute();
    void error_missing_after_and();
    void error_missing_size_operator();
    void error_invalid_type_value();
    void error_missing_string_value();
    void error_leading_dash();
    void error_unterminated_quote();
    void error_empty_parens();
    void error_too_complex();

    // --- Kad keyword source ---
    void kadKeywordSource_skipsNotSide();
    void kadKeywordSource_skipsAttributes();
    void kadKeywordSource_skipsOrBranches();
    void searchExpressionError_kadKeywordTooShort();
    void hashTerm_serverOnly();

    // --- Global-search packet opcode selection (buildGlobalSearchPacket) ---
    void globalSearch_legacyReq_whenNoFlags();
    void globalSearch_req2_whenExtGetFiles();
    void globalSearch_req3_whenExtGetFilesAndLargeFiles();
    void globalSearch_req3_metaFlags();
    void globalSearch_skip_when64BitAndNoLargeFiles();
    void globalSearch_carriesHashTerm();
};

// Helper to check the i-th element of the expression
static void verifyAttr(const SearchExpr& expr, std::size_t index,
                        const QByteArray& expectedStr, int expectedTag = FT_FILENAME)
{
    QVERIFY2(index < expr.m_expr.size(),
             qPrintable(QStringLiteral("Index %1 out of range (size=%2)")
                            .arg(index).arg(expr.m_expr.size())));
    QCOMPARE(expr.m_expr[index].m_str, expectedStr);
    QCOMPARE(expr.m_expr[index].m_tag, expectedTag);
}

static void verifyOp(const SearchExpr& expr, std::size_t index,
                      const char* expectedToken)
{
    QVERIFY2(index < expr.m_expr.size(),
             qPrintable(QStringLiteral("Index %1 out of range (size=%2)")
                            .arg(index).arg(expr.m_expr.size())));
    QCOMPARE(expr.m_expr[index].m_str, QByteArray(expectedToken));
}

static void verifyNumeric(const SearchExpr& expr, std::size_t index,
                           int expectedTag, uint32 expectedOp, uint64 expectedNum)
{
    QVERIFY2(index < expr.m_expr.size(),
             qPrintable(QStringLiteral("Index %1 out of range (size=%2)")
                            .arg(index).arg(expr.m_expr.size())));
    QCOMPARE(expr.m_expr[index].m_tag, expectedTag);
    QCOMPARE(expr.m_expr[index].m_integerOperator, expectedOp);
    QCOMPARE(expr.m_expr[index].m_num, expectedNum);
}

// -----------------------------------------------------------------------
// Basic keywords
// -----------------------------------------------------------------------

void tst_SearchExprParser::empty_input()
{
    auto r = parseSearchExpression(QStringLiteral(""));
    QVERIFY(r.success());
    QVERIFY(r.expr.m_expr.empty());
}

void tst_SearchExprParser::related_search_is_one_keyword()
{
    // "Search Related Files" is an ordinary search for related::<hash>[::<hash>…]
    // (srchybrid/SearchResultsWnd.cpp:1665-1692); the colons must not split it.
    const QString expr = QStringLiteral(
        "related::0123456789ABCDEF0123456789ABCDEF::FEDCBA9876543210FEDCBA9876543210");
    auto r = parseSearchExpression(expr);
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, expr.toUtf8().constData());
}

void tst_SearchExprParser::single_keyword()
{
    auto r = parseSearchExpression(QStringLiteral("music"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, "music");
}

void tst_SearchExprParser::two_keywords_implicitAnd()
{
    // "a b" → [AND, a, b]  (prefix notation)
    auto r = parseSearchExpression(QStringLiteral("a b"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyAttr(r.expr, 1, "a");
    verifyAttr(r.expr, 2, "b");
}

void tst_SearchExprParser::three_keywords_implicitAnd()
{
    // "a b c" → [AND, AND, a, b, c]  (left-associative)
    auto r = parseSearchExpression(QStringLiteral("a b c"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyOp(r.expr, 1, kSearchOpTokenAnd);
    verifyAttr(r.expr, 2, "a");
    verifyAttr(r.expr, 3, "b");
    verifyAttr(r.expr, 4, "c");
}

void tst_SearchExprParser::explicit_and()
{
    auto r = parseSearchExpression(QStringLiteral("a AND b"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyAttr(r.expr, 1, "a");
    verifyAttr(r.expr, 2, "b");
}

void tst_SearchExprParser::explicit_or()
{
    auto r = parseSearchExpression(QStringLiteral("a OR b"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenOr);
    verifyAttr(r.expr, 1, "a");
    verifyAttr(r.expr, 2, "b");
}

void tst_SearchExprParser::explicit_not()
{
    auto r = parseSearchExpression(QStringLiteral("a NOT b"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenNot);
    verifyAttr(r.expr, 1, "a");
    verifyAttr(r.expr, 2, "b");
}

// -----------------------------------------------------------------------
// Operator precedence
// -----------------------------------------------------------------------

void tst_SearchExprParser::or_binds_tighter_than_and()
{
    // "a AND b OR c" → AND(a, OR(b, c)) → [AND, a, OR, b, c]
    auto r = parseSearchExpression(QStringLiteral("a AND b OR c"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyAttr(r.expr, 1, "a");
    verifyOp(r.expr, 2, kSearchOpTokenOr);
    verifyAttr(r.expr, 3, "b");
    verifyAttr(r.expr, 4, "c");
}

void tst_SearchExprParser::not_binds_tighter_than_or()
{
    // "a OR b NOT c" → OR(a, NOT(b, c)) → [OR, a, NOT, b, c]
    auto r = parseSearchExpression(QStringLiteral("a OR b NOT c"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenOr);
    verifyAttr(r.expr, 1, "a");
    verifyOp(r.expr, 2, kSearchOpTokenNot);
    verifyAttr(r.expr, 3, "b");
    verifyAttr(r.expr, 4, "c");
}

void tst_SearchExprParser::mixed_and_or_not()
{
    // "a b OR c AND d" = AND(AND(a, OR(b, c)), d) → [AND, AND, a, OR, b, c, d]
    auto r = parseSearchExpression(QStringLiteral("a b OR c AND d"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{7});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyOp(r.expr, 1, kSearchOpTokenAnd);
    verifyAttr(r.expr, 2, "a");
    verifyOp(r.expr, 3, kSearchOpTokenOr);
    verifyAttr(r.expr, 4, "b");
    verifyAttr(r.expr, 5, "c");
    verifyAttr(r.expr, 6, "d");
}

// -----------------------------------------------------------------------
// Dash prefix NOT
// -----------------------------------------------------------------------

void tst_SearchExprParser::dash_not()
{
    // "a -b" → NOT(a, b) → [NOT, a, b]
    auto r = parseSearchExpression(QStringLiteral("a -b"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenNot);
    verifyAttr(r.expr, 1, "a");
    verifyAttr(r.expr, 2, "b");
}

void tst_SearchExprParser::dash_not_with_keyword_before()
{
    // "a b -c" → AND(a, NOT(b, c)) → [AND, a, NOT, b, c]
    auto r = parseSearchExpression(QStringLiteral("a b -c"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyAttr(r.expr, 1, "a");
    verifyOp(r.expr, 2, kSearchOpTokenNot);
    verifyAttr(r.expr, 3, "b");
    verifyAttr(r.expr, 4, "c");
}

void tst_SearchExprParser::dash_not_chained()
{
    // "movie -1080p -720p" → NOT(NOT(movie, 1080p), 720p): NOT is left-associative
    auto r = parseSearchExpression(QStringLiteral("movie -1080p -720p"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenNot);
    verifyOp(r.expr, 1, kSearchOpTokenNot);
    verifyAttr(r.expr, 2, "movie");
    verifyAttr(r.expr, 3, "1080p");
    verifyAttr(r.expr, 4, "720p");
}

void tst_SearchExprParser::dash_inside_keyword_is_part_of_it()
{
    // Only a leading '-' is NOT (MFC Scanner.l REJECTs it); "spider-man" stays whole
    auto r = parseSearchExpression(QStringLiteral("spider-man"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, "spider-man");
}

void tst_SearchExprParser::dash_not_quoted_phrase()
{
    auto r = parseSearchExpression(QStringLiteral("movie -\"director cut\""));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenNot);
    verifyAttr(r.expr, 1, "movie");
    verifyAttr(r.expr, 2, "director cut");
}

void tst_SearchExprParser::guideExamples_parse()
{
    // Every example in docs/search-syntax.md
    for (const char* e : {"matrix reloaded", "matrix AND reloaded", "matrix OR reloaded",
                          "matrix -1080p", "matrix NOT 1080p", "\"matrix reloaded\"",
                          "matrix (dvdrip OR bdrip)", "matrix -1080p -720p -cam",
                          "matrix -\"director cut\"", "matrix -1080p @size>700 @type=video",
                          "\"pink floyd\" @type=audio @bitrate>=256",
                          "linux iso @size>=4G @sources>10", "matrix -@ext=avi",
                          "@length>1:30:00 @codec=h264 @artist=\"pink floyd\" @ava>3",
                          "matrix (reloaded OR revolutions)"}) {
        const auto r = parseSearchExpression(QString::fromUtf8(e));
        QVERIFY2(r.success(), e);
    }
}

// -----------------------------------------------------------------------
// Parentheses
// -----------------------------------------------------------------------

void tst_SearchExprParser::simple_parens()
{
    auto r = parseSearchExpression(QStringLiteral("(a)"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, "a");
}

void tst_SearchExprParser::nested_parens()
{
    auto r = parseSearchExpression(QStringLiteral("((a))"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, "a");
}

void tst_SearchExprParser::parens_override_precedence()
{
    // "(a OR b) AND c" → AND(OR(a, b), c) → [AND, OR, a, b, c]
    auto r = parseSearchExpression(QStringLiteral("(a OR b) AND c"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyOp(r.expr, 1, kSearchOpTokenOr);
    verifyAttr(r.expr, 2, "a");
    verifyAttr(r.expr, 3, "b");
    verifyAttr(r.expr, 4, "c");
}

// -----------------------------------------------------------------------
// Quoted strings
// -----------------------------------------------------------------------

void tst_SearchExprParser::quoted_string()
{
    auto r = parseSearchExpression(QStringLiteral("\"exact phrase\""));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, "exact phrase");
}

void tst_SearchExprParser::quoted_string_with_escape()
{
    auto r = parseSearchExpression(QStringLiteral("\"hello\\tworld\""));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("hello\tworld"));
}

void tst_SearchExprParser::quoted_string_keepQuoted()
{
    auto r = parseSearchExpression(QStringLiteral("\"test\""), true);
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("\"test\""));
}

void tst_SearchExprParser::empty_quoted_string_skipped()
{
    // Empty quoted string followed by a keyword → just the keyword
    auto r = parseSearchExpression(QStringLiteral("\"\" music"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyAttr(r.expr, 0, "music");
}

// -----------------------------------------------------------------------
// Attribute filters: @size
// -----------------------------------------------------------------------

void tst_SearchExprParser::size_greater()
{
    auto r = parseSearchExpression(QStringLiteral("@size>10M"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 10 * 1024 * 1024);
}

void tst_SearchExprParser::size_equal_megabytes()
{
    auto r = parseSearchExpression(QStringLiteral("@size=100M"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_EQUAL, 100ULL * 1024 * 1024);
}

void tst_SearchExprParser::size_with_bytes_suffix()
{
    auto r = parseSearchExpression(QStringLiteral("@size>1024B"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 1024);
}

void tst_SearchExprParser::size_with_kilobytes_suffix()
{
    auto r = parseSearchExpression(QStringLiteral("@size>10K"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 10 * 1024);
}

void tst_SearchExprParser::size_with_gigabytes_suffix()
{
    auto r = parseSearchExpression(QStringLiteral("@size>1G"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 1ULL * 1024 * 1024 * 1024);
}

void tst_SearchExprParser::size_default_megabytes()
{
    // No suffix → default MB
    auto r = parseSearchExpression(QStringLiteral("@size>10"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 10 * 1024 * 1024);
}

// -----------------------------------------------------------------------
// Attribute filters: @type
// -----------------------------------------------------------------------

void tst_SearchExprParser::type_audio()
{
    auto r = parseSearchExpression(QStringLiteral("@type=audio"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{1});
    QCOMPARE(r.expr.m_expr[0].m_tag, FT_FILETYPE);
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_AUDIO));
}

void tst_SearchExprParser::type_video()
{
    auto r = parseSearchExpression(QStringLiteral("@type=video"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_VIDEO));
}

void tst_SearchExprParser::type_image()
{
    auto r = parseSearchExpression(QStringLiteral("@type=image"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_IMAGE));

    // Also accept "img"
    auto r2 = parseSearchExpression(QStringLiteral("@type=img"));
    QVERIFY(r2.success());
    QCOMPARE(r2.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_IMAGE));
}

void tst_SearchExprParser::type_document()
{
    auto r = parseSearchExpression(QStringLiteral("@type=document"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_DOCUMENT));
}

void tst_SearchExprParser::type_program()
{
    auto r = parseSearchExpression(QStringLiteral("@type=program"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_PROGRAM));
}

void tst_SearchExprParser::type_archive()
{
    auto r = parseSearchExpression(QStringLiteral("@type=archive"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_ARCHIVE));
}

void tst_SearchExprParser::type_iso()
{
    auto r = parseSearchExpression(QStringLiteral("@type=iso"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_CDIMAGE));

    // Also accept "cd"
    auto r2 = parseSearchExpression(QStringLiteral("@type=cd"));
    QVERIFY(r2.success());
    QCOMPARE(r2.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_CDIMAGE));
}

void tst_SearchExprParser::type_abbreviation()
{
    // Minimum 3-char abbreviation: "aud" → Audio
    auto r = parseSearchExpression(QStringLiteral("@type=aud"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray(ED2KFTSTR_AUDIO));
}

// -----------------------------------------------------------------------
// Attribute filters: other
// -----------------------------------------------------------------------

void tst_SearchExprParser::ext_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@ext=mp3"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_tag, FT_FILEFORMAT);
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("mp3"));
}

void tst_SearchExprParser::sources_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@sources>=5"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_SOURCES, ED2K_SEARCH_OP_GREATER_EQUAL, 5);
}

void tst_SearchExprParser::complete_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@complete>3"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_COMPLETE_SOURCES, ED2K_SEARCH_OP_GREATER, 3);
}

void tst_SearchExprParser::rating_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@rating>=3"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_FILERATING, ED2K_SEARCH_OP_GREATER_EQUAL, 3);
}

void tst_SearchExprParser::bitrate_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@bitrate>128"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_MEDIA_BITRATE, ED2K_SEARCH_OP_GREATER, 128);
}

void tst_SearchExprParser::codec_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@codec=mp3"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_tag, FT_MEDIA_CODEC);
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("mp3"));
}

void tst_SearchExprParser::title_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@title=test"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_tag, FT_MEDIA_TITLE);
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("test"));
}

void tst_SearchExprParser::album_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@album=greatest"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_tag, FT_MEDIA_ALBUM);
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("greatest"));
}

void tst_SearchExprParser::artist_filter()
{
    auto r = parseSearchExpression(QStringLiteral("@artist=beatles"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr[0].m_tag, FT_MEDIA_ARTIST);
    QCOMPARE(r.expr.m_expr[0].m_str, QByteArray("beatles"));
}

// -----------------------------------------------------------------------
// Attribute filter: @length
// -----------------------------------------------------------------------

void tst_SearchExprParser::length_seconds()
{
    auto r = parseSearchExpression(QStringLiteral("@length>90s"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_MEDIA_LENGTH, ED2K_SEARCH_OP_GREATER, 90);
}

void tst_SearchExprParser::length_minutes()
{
    auto r = parseSearchExpression(QStringLiteral("@length>3m"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_MEDIA_LENGTH, ED2K_SEARCH_OP_GREATER, 180);
}

void tst_SearchExprParser::length_hours()
{
    auto r = parseSearchExpression(QStringLiteral("@length>1h"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_MEDIA_LENGTH, ED2K_SEARCH_OP_GREATER, 3600);
}

void tst_SearchExprParser::length_colon_ms()
{
    // 1:30 = 90 seconds
    auto r = parseSearchExpression(QStringLiteral("@length>1:30"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_MEDIA_LENGTH, ED2K_SEARCH_OP_GREATER, 90);
}

void tst_SearchExprParser::length_colon_hms()
{
    // 1:02:30 = 3600 + 120 + 30 = 3750
    auto r = parseSearchExpression(QStringLiteral("@length>1:02:30"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_MEDIA_LENGTH, ED2K_SEARCH_OP_GREATER, 3750);
}

// -----------------------------------------------------------------------
// Attribute abbreviations
// -----------------------------------------------------------------------

void tst_SearchExprParser::attr_abbreviation_3chars()
{
    // @siz is valid (minimum 3 chars for "size")
    auto r = parseSearchExpression(QStringLiteral("@siz>10M"));
    QVERIFY(r.success());
    verifyNumeric(r.expr, 0, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 10 * 1024 * 1024);

    // @si is too short → error
    auto r2 = parseSearchExpression(QStringLiteral("@si>10M"));
    QVERIFY(!r2.success());
}

// -----------------------------------------------------------------------
// Comparison operators
// -----------------------------------------------------------------------

void tst_SearchExprParser::all_comparison_operators()
{
    auto test = [](const QString& op, uint32 expected) {
        auto r = parseSearchExpression(QStringLiteral("@sources%1100").arg(op));
        QVERIFY2(r.success(), qPrintable(r.errors.join(QStringLiteral("; "))));
        QCOMPARE(r.expr.m_expr[0].m_integerOperator, expected);
    };

    test(QStringLiteral("="),  ED2K_SEARCH_OP_EQUAL);
    test(QStringLiteral(">"),  ED2K_SEARCH_OP_GREATER);
    test(QStringLiteral("<"),  ED2K_SEARCH_OP_LESS);
    test(QStringLiteral(">="), ED2K_SEARCH_OP_GREATER_EQUAL);
    test(QStringLiteral("<="), ED2K_SEARCH_OP_LESS_EQUAL);
    test(QStringLiteral("<>"), ED2K_SEARCH_OP_NOTEQUAL);
}

// -----------------------------------------------------------------------
// Complex expressions
// -----------------------------------------------------------------------

// The payload a server search sends: the expression AND every filter of the dialog.
// (MFC GetSearchPacket, srchybrid/SearchResultsWnd.cpp:1031-1065.)
void tst_SearchExprParser::ed2kPayload_carriesTheFilters()
{
    SearchParams params;
    params.expression = QStringLiteral("holiday");
    params.type = SearchType::Ed2kServer;
    const QByteArray bare = buildSearchTermsPayload(params);
    QVERIFY(!bare.isEmpty());

    params.minSize = 1000;
    params.extension = QStringLiteral("mkv");
    params.availability = 5;
    params.fileType = QStringLiteral("Video");
    const QByteArray filtered = buildSearchTermsPayload(params);

    // num32 term: 03 <value LE> <op> <namelen 1> <tag>
    const auto num32 = [](uint32 value, uint8 op, uint8 tag) {
        QByteArray t(1, char(0x03));
        for (int i = 0; i < 4; ++i)
            t += char((value >> (8 * i)) & 0xFF);
        t += char(op);
        t += QByteArray::fromHex("0100");
        t += char(tag);
        return t;
    };
    // string metatag: 02 <len> <text> <namelen 1> <tag>
    const auto strTag = [](const QByteArray& text, uint8 tag) {
        QByteArray t(1, char(0x02));
        t += char(text.size());
        t += char(0);
        t += text;
        t += QByteArray::fromHex("0100");
        t += char(tag);
        return t;
    };
    QVERIFY(filtered.size() > bare.size());
    QVERIFY(filtered.contains(num32(1000, ED2K_SEARCH_OP_GREATER_EQUAL, FT_FILESIZE)));
    QVERIFY(filtered.contains(num32(5, ED2K_SEARCH_OP_GREATER_EQUAL, FT_SOURCES)));
    QVERIFY(filtered.contains(strTag("mkv", FT_FILEFORMAT)));
    QVERIFY(filtered.contains(strTag("Video", FT_FILETYPE)));
}

void tst_SearchExprParser::ed2kPayload_sizeAbove4GiB_data()
{
    QTest::addColumn<bool>("supports64Bit");
    QTest::newRow("server reads 64-bit terms") << true;
    QTest::newRow("server does not: clamped") << false;
}

void tst_SearchExprParser::ed2kPayload_sizeAbove4GiB()
{
    QFETCH(bool, supports64Bit);

    SearchParams params;
    params.expression = QStringLiteral("holiday");
    params.minSize = uint64{5} * 1024 * 1024 * 1024;

    bool uses64Bit = !supports64Bit;
    const QByteArray payload = buildSearchTermsPayload(params, {}, supports64Bit, &uses64Bit);
    QCOMPARE(uses64Bit, supports64Bit);

    const QByteArray clamped = QByteArray::fromHex("03ffffffff");
    QByteArray wide(1, char(0x08));
    for (int i = 0; i < 8; ++i)
        wide += char((params.minSize >> (8 * i)) & 0xFF);
    QCOMPARE(payload.contains(wide), supports64Bit);
    QCOMPARE(payload.contains(clamped), !supports64Bit);
}

// Servers and Kad nodes file archives and CD images under "Pro".
void tst_SearchExprParser::payload_archivesAreSearchedAsPro()
{
    SearchParams params;
    params.expression = QStringLiteral("backup");
    for (const char* type : {"Arc", "Iso", "Pro"}) {
        params.fileType = QString::fromLatin1(type);
        const QByteArray payload = buildSearchTermsPayload(params);
        const QByteArray proTerm = QByteArray::fromHex("020300").append("Pro");
        QVERIFY2(payload.contains(proTerm), type);
        QVERIFY2(!payload.contains("Arc") && !payload.contains("Iso"), type);
    }
}

// Servers match a quoted string as a phrase only if the quotes reach them (MFC
// GetSearchPacket keeps them for every target).
void tst_SearchExprParser::ed2kPayload_keepsQuotedPhrase()
{
    SearchParams params;
    params.expression = QStringLiteral("\"matrix reloaded\" dvd");
    params.type = SearchType::Ed2kGlobal;
    const QByteArray payload = buildSearchTermsPayload(params);
    QVERIFY(payload.contains("\"matrix reloaded\""));
    QVERIFY(payload.contains("dvd"));
    QVERIFY(!payload.contains("\"dvd\""));
}

void tst_SearchExprParser::keyword_with_size_filter()
{
    // "music @size>10M" → AND(music, @size>10M)
    auto r = parseSearchExpression(QStringLiteral("music @size>10M"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{3});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyAttr(r.expr, 1, "music");
    verifyNumeric(r.expr, 2, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 10 * 1024 * 1024);
}

void tst_SearchExprParser::keyword_with_multiple_filters()
{
    // "music @type=audio @size>5M"
    auto r = parseSearchExpression(QStringLiteral("music @type=audio @size>5M"));
    QVERIFY(r.success());
    QCOMPARE(r.expr.m_expr.size(), std::size_t{5});
    verifyOp(r.expr, 0, kSearchOpTokenAnd);
    verifyOp(r.expr, 1, kSearchOpTokenAnd);
    verifyAttr(r.expr, 2, "music");
    // index 3: @type=audio
    QCOMPARE(r.expr.m_expr[3].m_tag, FT_FILETYPE);
    QCOMPARE(r.expr.m_expr[3].m_str, QByteArray(ED2KFTSTR_AUDIO));
    // index 4: @size>5M
    verifyNumeric(r.expr, 4, FT_FILESIZE, ED2K_SEARCH_OP_GREATER, 5 * 1024 * 1024);
}

// -----------------------------------------------------------------------
// Error cases
// -----------------------------------------------------------------------

void tst_SearchExprParser::error_unclosed_paren()
{
    auto r = parseSearchExpression(QStringLiteral("(a OR b"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Missing closing ')'"));
}

void tst_SearchExprParser::error_unknown_attribute()
{
    auto r = parseSearchExpression(QStringLiteral("@unknown=test"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Unknown search attribute '@unknown'"));
}

void tst_SearchExprParser::error_missing_after_and()
{
    auto r = parseSearchExpression(QStringLiteral("a AND"));
    QVERIFY(!r.success());
}

void tst_SearchExprParser::error_missing_size_operator()
{
    auto r = parseSearchExpression(QStringLiteral("@size 10M"));
    QVERIFY(!r.success());
}

void tst_SearchExprParser::error_invalid_type_value()
{
    auto r = parseSearchExpression(QStringLiteral("@type=foobar"));
    QVERIFY(!r.success());
}

void tst_SearchExprParser::error_missing_string_value()
{
    auto r = parseSearchExpression(QStringLiteral("@ext="));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Syntax error in '@ext' search attribute"));
}

void tst_SearchExprParser::error_leading_dash()
{
    // NOT is binary in MFC Parser.y: there must be something to exclude from
    auto r = parseSearchExpression(QStringLiteral("-1080p movie"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Missing left side for NOT operator"));

    r = parseSearchExpression(QStringLiteral("movie -"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Missing right side for NOT operator"));
}

void tst_SearchExprParser::error_unterminated_quote()
{
    // MFC Scanner.l: EOF before the closing quote is IDS_SEARCH_UNTERMSTRING
    auto r = parseSearchExpression(QStringLiteral("\"the matrix"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Unterminated string"));
}

void tst_SearchExprParser::error_empty_parens()
{
    auto r = parseSearchExpression(QStringLiteral("a ()"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Missing expression for '(' ')'"));
}

void tst_SearchExprParser::error_too_complex()
{
    // 11 words = 10 implicit ANDs: the most MFC accepts (SearchResultsWnd.cpp:768)
    auto r = parseSearchExpression(QStringLiteral("a b c d e f g h i j k"));
    QVERIFY(r.success());

    r = parseSearchExpression(QStringLiteral("a b c d e f g h i j k l"));
    QVERIFY(!r.success());
    QCOMPARE(r.errors[0], QStringLiteral("Expression too complex"));
}

// -----------------------------------------------------------------------
// Kad keyword source — the words a Kad target may be picked from
// -----------------------------------------------------------------------

void tst_SearchExprParser::kadKeywordSource_skipsNotSide()
{
    // A word after '-' must never be the Kad target: every file filed under it
    // fails the expression, so the search would come back empty.
    QCOMPARE(kadKeywordSource(QStringLiteral("movie -1080p")), QStringLiteral("movie"));
    QCOMPARE(kadKeywordSource(QStringLiteral("movie trailer -1080p -720p")),
             QStringLiteral("movie trailer"));
    QCOMPARE(kadKeywordSource(QStringLiteral("movie NOT (1080p OR 720p)")), QStringLiteral("movie"));
    QVERIFY(!kadKeywordOnlyInOr(QStringLiteral("movie -1080p")));
}

void tst_SearchExprParser::kadKeywordSource_skipsAttributes()
{
    // The raw text would offer "size" as the first word
    QCOMPARE(kadKeywordSource(QStringLiteral("@size>100 movie")), QStringLiteral("movie"));
    QCOMPARE(kadKeywordSource(QStringLiteral("@type=video")), QString());
    QVERIFY(!kadKeywordOnlyInOr(QStringLiteral("@type=video")));
}

void tst_SearchExprParser::searchExpressionError_kadKeywordTooShort()
{
    QCOMPARE(searchExpressionError(QStringLiteral("ab cd"), SearchType::Kademlia),
             kadKeywordTooShortError());
    // An excluded word does not count as the keyword
    QCOMPARE(searchExpressionError(QStringLiteral("ab -matrix"), SearchType::Kademlia),
             kadKeywordTooShortError());
    QCOMPARE(searchExpressionError(QStringLiteral("@type=video"), SearchType::Kademlia),
             kadKeywordTooShortError());
    QVERIFY(searchExpressionError(QStringLiteral("matrix -ab"), SearchType::Kademlia).isEmpty());
    // Servers have no keyword length rule
    QVERIFY(searchExpressionError(QStringLiteral("ab cd"), SearchType::Ed2kServer).isEmpty());
}

void tst_SearchExprParser::hashTerm_serverOnly()
{
    const QString hash = QStringLiteral("ed2k::31D6CFE0D16AE931B73C59D7E0C089C0");
    QVERIFY(hasEd2kHashTerm(hash));
    QVERIFY(hasEd2kHashTerm(hash.toLower()));
    QVERIFY(hasEd2kHashTerm(QStringLiteral("movie ") + hash));
    // a pasted file link becomes the same term
    QVERIFY(hasEd2kHashTerm(QStringLiteral(
        "ed2k://|file|a.txt|10|31D6CFE0D16AE931B73C59D7E0C089C0|/")));
    QVERIFY(!hasEd2kHashTerm(QStringLiteral("ed2k::31D6CFE0")));
    QVERIFY(!hasEd2kHashTerm(QStringLiteral("31D6CFE0D16AE931B73C59D7E0C089C0")));
    QVERIFY(!hasEd2kHashTerm(QStringLiteral("matrix")));

    QVERIFY(!searchExpressionError(hash, SearchType::Kademlia).isEmpty());
    QVERIFY(searchExpressionError(hash, SearchType::Ed2kServer).isEmpty());
    QVERIFY(searchExpressionError(hash, SearchType::Automatic).isEmpty());
}

void tst_SearchExprParser::kadKeywordSource_skipsOrBranches()
{
    QCOMPARE(kadKeywordSource(QStringLiteral("(desktop OR server) ubuntu")), QStringLiteral("ubuntu"));
    QCOMPARE(kadKeywordSource(QStringLiteral("desktop OR server")), QString());
    QVERIFY(kadKeywordOnlyInOr(QStringLiteral("desktop OR server")));
    QCOMPARE(kadKeywordSource(QStringLiteral("-x")), QString());   // does not parse
}

// ---------------------------------------------------------------------------
// buildGlobalSearchPacket — opcode selection from server UDP flags
// (port of MFC CSearchResultsWnd::OnTimer, SearchResultsWnd.cpp:267-303)
// ---------------------------------------------------------------------------

void tst_SearchExprParser::globalSearch_legacyReq_whenNoFlags()
{
    const QByteArray terms = parseSearchExpression(QStringLiteral("eMule")).expr.toBytes();
    QVERIFY(!terms.isEmpty());

    Server srv(0x01020304, 4661);   // no UDP flags learned yet
    auto pkt = buildGlobalSearchPacket(srv, terms, /*is64BitSearch*/ false);
    QVERIFY(pkt != nullptr);
    QCOMPARE(pkt->opcode, static_cast<uint8>(OP_GLOBSEARCHREQ));
    QCOMPARE(pkt->prot, static_cast<uint8>(OP_EDONKEYPROT));
    // Legacy body is exactly the search tree.
    QCOMPARE(pkt->size, static_cast<uint32>(terms.size()));
}

void tst_SearchExprParser::globalSearch_req2_whenExtGetFiles()
{
    const QByteArray terms = parseSearchExpression(QStringLiteral("eMule")).expr.toBytes();
    Server srv(0x01020304, 4661);
    srv.setUDPFlags(SrvUdpFlag::ExtGetFiles);
    auto pkt = buildGlobalSearchPacket(srv, terms, /*is64BitSearch*/ false);
    QVERIFY(pkt != nullptr);
    QCOMPARE(pkt->opcode, static_cast<uint8>(OP_GLOBSEARCHREQ2));
    QCOMPARE(pkt->size, static_cast<uint32>(terms.size()));
}

void tst_SearchExprParser::globalSearch_req3_whenExtGetFilesAndLargeFiles()
{
    const QByteArray terms = parseSearchExpression(QStringLiteral("eMule")).expr.toBytes();
    Server srv(0x01020304, 4661);
    srv.setUDPFlags(SrvUdpFlag::ExtGetFiles | SrvUdpFlag::LargeFiles);
    auto pkt = buildGlobalSearchPacket(srv, terms, /*is64BitSearch*/ false);
    QVERIFY(pkt != nullptr);
    QCOMPARE(pkt->opcode, static_cast<uint8>(OP_GLOBSEARCHREQ3));
    // REQ3 prepends <uint32 tagCount=1> + a CT_SERVER_UDPSEARCH_FLAGS new-ed2k tag,
    // so the body is strictly larger than the bare search tree, and the first 4
    // bytes are the tag count (1).
    QVERIFY(pkt->size > static_cast<uint32>(terms.size()));
    const auto* body = reinterpret_cast<const uint8*>(pkt->pBuffer);
    const uint32 tagCount = static_cast<uint32>(body[0])
                          | (static_cast<uint32>(body[1]) << 8)
                          | (static_cast<uint32>(body[2]) << 16)
                          | (static_cast<uint32>(body[3]) << 24);
    QCOMPARE(tagCount, 1u);
}

// The REQ3 tag asks for meta rows (0x02) by default and declines every catalogue
// row (0x04) when declineMeta is set — never both (enodemeta amendment 29).
void tst_SearchExprParser::globalSearch_req3_metaFlags()
{
    const QByteArray terms = parseSearchExpression(QStringLiteral("eMule")).expr.toBytes();
    Server srv(0x01020304, 4661);
    srv.setUDPFlags(SrvUdpFlag::ExtGetFiles | SrvUdpFlag::LargeFiles);

    const auto flagsOf = [&](bool declineMeta) {
        auto pkt = buildGlobalSearchPacket(srv, terms, /*is64BitSearch*/ false, declineMeta);
        if (!pkt || pkt->opcode != OP_GLOBSEARCHREQ3)
            return ~0u;
        SafeMemFile data(reinterpret_cast<const uint8*>(pkt->pBuffer), pkt->size);
        if (data.readUInt32() != 1)
            return ~0u;
        const Tag tag(data, false);
        if (tag.nameId() != CT_SERVER_UDPSEARCH_FLAGS || !tag.isInt())
            return ~0u;
        return tag.intValue();
    };

    const uint32 wanted = flagsOf(false);
    const uint32 declined = flagsOf(true);
    qInfo("input: declineMeta=false/true; output: flags=0x%02X/0x%02X", wanted, declined);
    QCOMPARE(wanted, static_cast<uint32>(SRVCAP_UDP_NEWTAGS_LARGEFILES | SRVCAP_UDP_META_SEARCH));
    QCOMPARE(declined, static_cast<uint32>(SRVCAP_UDP_NEWTAGS_LARGEFILES | SRVCAP_UDP_NO_META));

    // REQ2 has no tag block: declining changes nothing there.
    Server legacy(0x01020304, 4661);
    legacy.setUDPFlags(SrvUdpFlag::ExtGetFiles);
    auto pkt = buildGlobalSearchPacket(legacy, terms, /*is64BitSearch*/ false, /*declineMeta*/ true);
    QVERIFY(pkt != nullptr);
    QCOMPARE(pkt->opcode, static_cast<uint8>(OP_GLOBSEARCHREQ2));
    QCOMPARE(pkt->size, static_cast<uint32>(terms.size()));
}

void tst_SearchExprParser::globalSearch_skip_when64BitAndNoLargeFiles()
{
    const QByteArray terms = parseSearchExpression(QStringLiteral("eMule")).expr.toBytes();
    Server srv(0x01020304, 4661);
    srv.setUDPFlags(SrvUdpFlag::ExtGetFiles);   // ext-get-files but NOT large files
    // A 64-bit search on a server without large-file support must be skipped.
    auto pkt = buildGlobalSearchPacket(srv, terms, /*is64BitSearch*/ true);
    QVERIFY(pkt == nullptr);
}

// The sweep sends the TCP search tree unchanged, so a hash term reaches every
// opcode as the same string leaf the server reads (eNode-go TestUDPHashSearch)
void tst_SearchExprParser::globalSearch_carriesHashTerm()
{
    const QByteArray leaf("ed2k::31D6CFE0D16AE931B73C59D7E0C089C0");
    SearchParams params;
    params.expression = QString::fromLatin1(leaf);
    const QByteArray terms = buildSearchTermsPayload(params, {});
    QVERIFY(terms.contains(leaf));
    for (const uint32 flags : {0u, SrvUdpFlag::ExtGetFiles,
                               SrvUdpFlag::ExtGetFiles | SrvUdpFlag::LargeFiles}) {
        Server srv(0x01020304, 4661);
        srv.setUDPFlags(flags);
        auto pkt = buildGlobalSearchPacket(srv, terms, /*is64BitSearch*/ false);
        QVERIFY(pkt != nullptr);
        const QByteArray body(pkt->pBuffer, static_cast<qsizetype>(pkt->size));
        QVERIFY(body.endsWith(terms));
    }
    // a pasted link becomes the same leaf
    params.expression = QStringLiteral("ed2k://|file|a.txt|10|31D6CFE0D16AE931B73C59D7E0C089C0|/");
    QVERIFY(buildSearchTermsPayload(params, {}).toLower().contains(leaf.toLower()));
}

void tst_SearchExprParser::fileName_isPlainWords()
{
    const auto words = [](const char* name, const char* keyword = "") {
        return fileNameSearchExpression(QString::fromUtf8(name), QString::fromUtf8(keyword));
    };
    // " - " is no NOT, brackets group nothing
    QCOMPARE(words("Batman - Imposter (One Shot) (2021).cbz"), QStringLiteral("batman imposter one shot 2021"));
    QCOMPARE(words("Movie :) OR Title () AND more.avi"), QStringLiteral("movie title and more"));
    // Kad's own split: the result filter compares whole words
    QCOMPARE(words("Don't Look Up.mkv"), QStringLiteral("don't look"));
    // '=' and a leading '@' are syntax
    QCOMPARE(words("@size a=bcd Linux.iso"), QStringLiteral("linux"));
    QCOMPARE(words("Urban Legend.avi", "Urban"), QStringLiteral("urban legend"));
    QCOMPARE(words("a.b"), QString());

    // a long name stays below the operator limit and keeps the keyword
    const QString longName = words("aaa1 aaa2 aaa3 aaa4 aaa5 aaa6 aaa7 aaa8 aaa9 bbb1 bbb2 bbb3 last.mkv", "last");
    QVERIFY(longName.split(u' ').contains(QStringLiteral("last")));
    for (const QString& e : {longName, words("Movie :) OR Title () AND more.avi"), words("Don't Look Up.mkv")}) {
        QCOMPARE(searchExpressionError(e, SearchType::Kademlia), QString());
        QCOMPARE(kadKeywordSource(e), e);   // every word required
    }
}

QTEST_MAIN(tst_SearchExprParser)
#include "tst_SearchExprParser.moc"
