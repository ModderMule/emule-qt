#pragma once

/// @file IndexerResult.h
/// @brief One search hit, and the RSS reader that produces them.
///
/// Deliberately **not** SearchFile. An ED2K result is an MD4 hash with source
/// counts and ED2K media tags; an indexer result is a title, an age, a category
/// and a download URL, with no hash and no notion of sources. Forcing them into
/// one model would lose columns from both.
///
/// One row type covers newznab and torznab, because one endpoint can serve both
/// and an aggregator's answer may mix them. The torznab fields are parsed and
/// carried today with nothing consuming them — that is the point of building the
/// module shared rather than building it twice.

#include "media/MediaFilter.h"

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <functional>

namespace eMule::indexer {

/// What a row's download is. Unknown = decide from the torznab fields.
enum class IndexerPayload : quint8 {
    Unknown = 0,
    Usenet = 1,
    Torrent = 2,
    Ed2k = 3,      ///< fileLink is an ed2k://|file| link
    Ed3k = 4,      ///< fileLink is an ed3k:file link
};

/// An ed2k or ed3k file link found in a feed.
struct FeedFileLink {
    IndexerPayload payload = IndexerPayload::Ed2k;
    QString link;   ///< as text: QUrl cannot hold an ed2k link
    QString hash;   ///< MD4 (32 hex) or ed3k root (64 hex), lower case
    QString name;
    qint64 size = 0;
};
/// The valid file links in @p text (plain or HTML), in order, one per file. No ed3k link
/// of a torrent (`bt=`).
[[nodiscard]] QList<FeedFileLink> feedFileLinksIn(QString text);

struct IndexerResult {
    /// Stable within a search: the indexer's slug plus the item guid. This is
    /// what GrabIndexerResult names and what the GUI restores a selection by, so
    /// it must survive a model reset and must not be a row index.
    QString id;

    /// Which account produced the row. Shown as a column, because with several
    /// indexers configured "who says so" is part of the answer.
    QString indexerName;

    QString title;
    QString guid;

    /// The .nzb or .torrent to fetch. Frequently carries the API key in its
    /// query, which is why grabbing happens daemon-side and this never reaches
    /// the GUI.
    QUrl downloadUrl;

    qint64 size = 0;
    QDateTime published;

    /// Resolved against the indexer's caps when possible, else the raw ids.
    QString category;
    QList<int> categoryIds;

    // -- newznab ------------------------------------------------------------
    int grabs = -1;              ///< -1 when the indexer does not report it.
    int files = -1;
    QString poster;
    QString group;
    /// newznab `coverurl`: poster art for movies/TV, shown in Details › Images only.
    QUrl coverUrl{};
    /// Shown as a warning colour. Any non-zero flag, until PasswordFlagTally finds
    /// the indexer puts that value on most of its rows.
    bool passwordProtected = false;
    /// The indexer says it is locked (flag 1, or nZEDb's 10) -- not "inner archive" (2)
    /// and not the unknowns (-1, 255, "n/a"). What the fake-file verdict goes by.
    bool passwordStated = false;
    /// The flag as sent ("1", "255", "n/a"). Empty when absent, "0", or a real passphrase.
    QString passwordFlag{};

    /// The passphrase itself, when the feed gave one.
    ///
    /// Newznab's `password` attribute is specified as a *flag* — 0 none, 1 maybe,
    /// 2 yes — and "-1" turns up in the wild too. But some indexers put the real
    /// passphrase in the same field, and a few put it in the title as
    /// `Release{{secret}}`. Empty whenever the value was a number or too short to
    /// be anything but a placeholder; see applyAttr().
    QString password{};

    // -- torznab ------------------------------------------------------------
    // Parsed now, consumed when a BitTorrent module exists. See §7.3.
    int seeders = -1;
    int peers = -1;
    QUrl magnetUrl{};
    QString infoHash{};

    /// Set by the parser on plain tracker RSS hints (bittorrent enclosure type,
    /// .torrent link, magnet link) or by a URL feed's network override.
    IndexerPayload payload = IndexerPayload::Unknown;

    /// The ed2k/ed3k file link that is the download; downloadUrl is empty then.
    QString fileLink{};

    /// `language` attribute, as short tags (normalizedLanguages); the indexer's word.
    QStringList audioLanguages{};
    /// `subs` attribute, the same way.
    QStringList subtitleLanguages{};
    /// `resolution` attribute as "1080p" (videoResolutionOf); empty: not stated.
    QString resolution{};

    /// {"2160p", "DV", "HDR"}: stated, else read from the title.
    [[nodiscard]] QStringList videoQuality() const { return videoQualityOf(title, resolution); }

    /// A row is Usenet-shaped when it has no torrent payload. An aggregator can
    /// return both kinds from one query, so the *row* decides where a grab goes,
    /// not the account's `kind`.
    [[nodiscard]] bool isUsenet() const
    {
        if (payload != IndexerPayload::Unknown)
            return payload == IndexerPayload::Usenet;
        return magnetUrl.isEmpty() && infoHash.isEmpty();
    }

    /// 20-byte v1 info hash, from the attribute or the magnet (hex or base32); empty: not stated.
    [[nodiscard]] QByteArray btInfoHash() const;

    /// "bt:v1:<40 HEX>", the id the torrent list and its history go by; empty: no torrent, no hash.
    [[nodiscard]] QString torrentId() const;

    /// Days since posting, or -1 when the indexer gave no date.
    [[nodiscard]] int ageDays() const;

    /// Whether the size is within [minSize, maxSize]; 0 = no bound. An unknown
    /// size (0) always passes: indexers that omit it would otherwise list nothing.
    [[nodiscard]] bool sizeWithin(qint64 minSize, qint64 maxSize) const
    {
        return size <= 0 || ((minSize <= 0 || size >= minSize) && (maxSize <= 0 || size <= maxSize));
    }

    /// Cross-indexer dedup key. **Heuristic**: the same release carries a
    /// different guid at every indexer, so there is nothing exact to match on
    /// and this falls back to title plus size. It will occasionally merge two
    /// distinct releases that share both, and miss a duplicate whose title
    /// differs by a tag. Do not let a caller assume it is precise.
    [[nodiscard]] QString dedupKey() const;
};

/// What one `t=search` response yielded.
struct IndexerSearchPage {
    QList<IndexerResult> results;
    int offset = 0;
    int total = -1;   ///< From newznab:response/@total; -1 when absent.
    QString error;    ///< Non-empty when the indexer returned an <error> document.
};

/// Whether @p body is a bencoded .torrent rather than an NZB. For rows whose
/// payload kind the feed did not state.
[[nodiscard]] bool looksLikeTorrentFile(const QByteArray& body);

/// Byte count from "1234", "1.5 GiB", "700 MB". 0 when unreadable.
[[nodiscard]] qint64 parseHumanSize(QStringView text);

/// Parse an RSS 2.0 search response.
///
/// @p indexerName and @p slug tag every row with its origin and build its id.
/// A document that is an `<error>` rather than an `<rss>` comes back with
/// `error` set and no rows — see parseIndexerError().
/// @p fileLinks: ed2k/ed3k file links count as downloads too. An item with one as its
/// link, enclosure or guid is that file; one with neither .nzb nor torrent gives a row
/// per link in its description.
[[nodiscard]] IndexerSearchPage parseIndexerSearch(const QByteArray& xml,
                                                   const QString& indexerName,
                                                   const QString& slug,
                                                   bool fileLinks = false);

/// Per-indexer memory of the `password` flag values it sends.
///
/// A value an indexer puts on most of its rows says nothing about one release:
/// an API bug, or a convention whoever configured the indexer knows. Such a value
/// stops marking rows. A rare value keeps marking them, specified or not.
class PasswordFlagTally {
public:
    /// A value on more than this share of the rows is skipped.
    static constexpr int kFlagSkipPercent = 50;
    /// Below this many rows the share means nothing: only 1, 2 and 10 mark a row.
    static constexpr int kFlagMinRows = 20;
    /// Distinct values counted per indexer; later ones get the small-sample rule.
    static constexpr int kMaxFlagValues = 32;
    /// Past this the counts are halved, so the rule follows an indexer that changes.
    static constexpr int kMaxRows = 10000;

    /// What a flag is counted under. PasswordFlagStore passes a hash, so the
    /// counts it writes carry no flag text.
    using KeyFn = std::function<QString(const QString& flag)>;

    /// Count @p page, then clear the password marks its skipped values set.
    /// A row with a real passphrase is left alone.
    void apply(IndexerSearchPage& page, const KeyFn& keyFor = {});

    [[nodiscard]] int rows() const { return m_rows; }
    [[nodiscard]] const QHash<QString, int>& counts() const { return m_counts; }
    /// Take over stored counts; nonsense (negative, more than @p rows) is dropped.
    void restore(int rows, const QHash<QString, int>& counts);

private:
    [[nodiscard]] bool isSkipped(const QString& flag, const QString& key) const;

    int m_rows = 0;
    QHash<QString, int> m_counts;
};

} // namespace eMule::indexer
