#pragma once

/// @file ArrCompat.h
/// @brief Pure helpers of the Sonarr/Radarr bridge: eD2K <-> qBittorrent/Torznab
///        translation, Torznab XML, Arr Wanted lists, Gluetun answers.
///
/// Arr only knows torrent clients and Torznab indexers. An eD2K file is passed off
/// as a torrent: its info hash is the MD4 padded to 40 hex digits with zeros, its
/// magnet carries name (dn) and size (xl), so a qBit `add` can rebuild the ed2k link.

#include <QDateTime>
#include <QJsonDocument>
#include <QList>
#include <QString>

#include <optional>
#include <utility>

namespace eMule::arr {

/// The eD2K file an Arr link names.
struct Ed2kRef {
    QString hashHex;   ///< 32 lowercase hex
    QString name;
    quint64 size = 0;
};

/// 40-hex info hash for an MD4: the hash plus eight zeros.
[[nodiscard]] QString btihForMd4(const QString& md4Hex);
/// The MD4 inside a padded info hash; empty when @p btih is not one.
[[nodiscard]] QString md4FromBtih(const QString& btih);

/// magnet:?xt=urn:btih:<md4>00000000&dn=<name>&xl=<size>
[[nodiscard]] QString magnetFor(const QString& md4Hex, const QString& name, quint64 size);
/// ed2k://|file|name|size|hash|/
[[nodiscard]] QString ed2kLinkFor(const Ed2kRef& ref);

/// An ed2k file link, or a magnet with a padded btih (or xt=urn:ed2k:) plus dn and xl.
[[nodiscard]] std::optional<Ed2kRef> parseArrLink(const QString& link);

/// What an eD2K download looks like to Arr (qBittorrent 4.x state names).
struct DownloadState {
    bool complete = false;
    bool completing = false;   ///< moving to incoming
    bool hashing = false;
    bool error = false;
    bool missing = false;      ///< its folder is not available (disk unplugged)
    bool paused = false;       ///< paused or stopped
    qint64 datarate = 0;
    int sources = 0;
};
[[nodiscard]] QString qbitState(const DownloadState& s);

/// A real torrent as Arr sees it (a GetTorrents row, BtState numbers).
struct TorrentState {
    int btState = 0;       ///< bt::BtState: 0 queued, 1 checking, 2 metadata, 3 down, 4 finished,
                           ///< 5 seeding, 6 checking resume, 7 paused, 8 error, 9 moving
    bool paused = false;
    bool complete = false; ///< every wanted byte here
    bool error = false;
    qint64 rateDown = 0;
    qint64 rateUp = 0;
};
[[nodiscard]] QString qbitTorrentState(const TorrentState& s);
/// The hash qBittorrent shows: v1, else the v2 hash cut to 40 hex. Lower case; empty without either.
[[nodiscard]] QString qbitTorrentHash(const QString& hashV1, const QString& hashV2);
/// qBit limit from a BtLimitMode (0 global, 1 unlimited, 2 custom): -2, -1 or @p custom.
[[nodiscard]] double qbitLimit(int mode, double custom);
/// qBit limit (-2 global, -1 none, else a value) -> {BtLimitMode, value × @p scale}; a custom
/// value under @p least becomes @p least (the engine reads 0 as no limit).
[[nodiscard]] std::pair<int, int> btLimit(double qbit, double scale, int least);

// --- Torznab -------------------------------------------------------------------

struct TorznabItem {
    QString title;
    QString hashHex;           ///< MD4
    QString fileName;
    quint64 size = 0;
    int category = 8000;       ///< newznab id
    int seeders = 0;           ///< complete sources
    int peers = 0;             ///< all sources
    QDateTime published;
    QString guid{};            ///< empty: the MD4. Another name of the same file needs its own
    QString imdbId{};          ///< digits, empty = unknown
};

/// t=caps
[[nodiscard]] QByteArray torznabCaps();
/// RSS 2.0 with torznab:attr rows; @p selfUrl is the feed's own address (atom:link).
/// @p total rows exist and @p items start at @p offset; total < 0: not stated.
[[nodiscard]] QByteArray torznabFeed(const QList<TorznabItem>& items, const QString& selfUrl,
                                     int offset = 0, int total = -1);
/// <error code=".." description=".."/>; 100 = bad key, 200 = missing parameter,
/// 202 = no such function, 900 = other.
[[nodiscard]] QByteArray torznabError(int code, const QString& description);

/// eD2K file type for newznab categories: Video, Audio, Doc, Pro or empty (any).
[[nodiscard]] QString ed2kTypeForCategories(const QList<int>& cats);
/// A row's newznab category: the first requested one in the same group, else one
/// guessed from the name (SxxEyy = TV).
[[nodiscard]] int categoryForResult(const QString& fileName, const QList<int>& requested);
/// "1,2000,5030" -> ints
[[nodiscard]] QList<int> parseCategories(const QString& text);
/// q plus SxxEyy (or Sxx without an episode) for t=tvsearch.
[[nodiscard]] QString tvQuery(const QString& q, const QString& season, const QString& episode);
/// Title without the extension, dots kept: what Arr parses.
[[nodiscard]] QString releaseTitle(const QString& fileName);
/// Every word of @p query is in @p fileName (case and separators ignored).
[[nodiscard]] bool nameMatchesQuery(const QString& fileName, const QString& query);

// --- Arr Wanted lists ----------------------------------------------------------

struct Episode {
    int season = 0;
    int number = 0;
    bool operator==(const Episode&) const = default;
};

/// "S01E05"
[[nodiscard]] QString episodeCode(const Episode& e);
/// S01E05, S1E5, S01E05E06, S01E05-06 and 1x05 in a file name.
[[nodiscard]] QList<Episode> episodesInName(const QString& fileName);

/// What one background search looks for: a movie, or the missing episodes of one series.
struct WantedTerm {
    QString title;              ///< a series without its "(2005)"
    int category = 0;           ///< 5000 TV, 2000 movie
    QString source;             ///< instance name
    int year = 0;               ///< 0 = unknown
    QList<Episode> episodes;    ///< any of them answers; empty = a movie
    QString imdbId;             ///< digits, may be empty

    /// Same key = one search. A title without a Kad keyword ("24") has one per episode.
    [[nodiscard]] QString key() const;
};

/// The eD2K/Kad expression: `title words (S01E05 OR 1x05)`. With more episodes than the
/// parser's operator limit takes, the title alone; the names are matched here anyway.
[[nodiscard]] QString searchExpression(const WantedTerm& term);
/// @p fileName holds the title (Ana's = Anas = Ana s) and an episode, or the movie's year.
[[nodiscard]] bool nameMatchesWanted(const QString& fileName, const WantedTerm& term);
/// Stricter: starts with the title, then only year and episode. Sure enough for an IMDb id.
[[nodiscard]] bool nameIsCertain(const QString& fileName, const WantedTerm& term);
/// `My.Movie.(Director,2009)` -> `My.Movie.(2009).(Director)`: Radarr reads the year right
/// behind the title only. Anything else comes back unchanged.
[[nodiscard]] QString withYearAfterTitle(const QString& releaseTitle, const WantedTerm& term);

/// t=tvsearch with season and episode; nullopt otherwise. Drops a trailing 20xx: Sonarr
/// sends "Doctor Who 2005" for "Doctor Who (2005)", file names lack it.
[[nodiscard]] std::optional<WantedTerm> termForEpisode(const QString& q, const QString& season,
                                                       const QString& episode);
/// "Title 2009"; nullopt without a year at the end.
[[nodiscard]] std::optional<WantedTerm> termForMovie(const QString& q);

/// Sonarr GET /api/v3/wanted/missing?includeSeries=true: a term per series.
[[nodiscard]] QList<WantedTerm> parseSonarrMissing(const QJsonDocument& doc, const QString& source);
/// Radarr GET /api/v3/movie: monitored, no file, available. At most @p max.
[[nodiscard]] QList<WantedTerm> parseRadarrMovies(const QJsonDocument& doc, const QString& source, int max);
/// Adds @p terms to @p list; the episodes of a series already there go to its term.
void mergeWanted(QList<WantedTerm>& list, const QList<WantedTerm>& terms);

// --- Gluetun -------------------------------------------------------------------

/// {"port":N} (v1/openvpn/portforwarded, v1/portforward) or {"ports":[N,..]}; 0 = none.
[[nodiscard]] quint16 parseGluetunPort(const QByteArray& json);
/// {"status":"running"} -> "running"
[[nodiscard]] QString parseGluetunStatus(const QByteArray& json);
/// {"public_ip":"…"}
[[nodiscard]] QString parseGluetunPublicIp(const QByteArray& json);

} // namespace eMule::arr
