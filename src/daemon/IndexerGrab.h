#pragma once

/// @file IndexerGrab.h
/// @brief Start an indexer search; fetch one result and hand it to its engine:
///        .torrent/magnet to Torrents, .nzb to the Usenet queue; store and test the
///        accounts. IPC and REST API share all of it.

#include "IndexerQuery.h"
#include "IndexerResult.h"
#include "IndexerSearchList.h"
#include "queue/UsenetHealth.h"
#include "prefs/IndexerConfig.h"

#include <QByteArray>
#include <QCborMap>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

namespace eMule {

/// A magnet URI handed back as text (magnet-only torznab row or a /dl redirect).
[[nodiscard]] bool isMagnetPayload(const QByteArray& payload);
/// A .torrent (bencoded dictionary) rather than an .nzb. An aggregator's rows
/// can be either kind, so the payload decides, not the account.
[[nodiscard]] bool isTorrentPayload(const QByteArray& payload);

/// An ed2k://|file| or ed3k:file link as text (a feed's row).
[[nodiscard]] bool isFileLinkPayload(const QByteArray& payload);

struct FileLinkAdd {
    enum class Outcome { Added, AlreadyHave, Invalid, Failed };
    Outcome outcome = Outcome::Failed;
    bool ed3k = false;
    QString id;      ///< MD4 or root, hex
    QString error;
};
/// Add an ed2k or ed3k file link. @p automatic (a feed): also skips what was downloaded or
/// cancelled before, as the clipboard watcher does.
[[nodiscard]] FileLinkAdd addFileLink(const QString& link, int category, bool paused, bool automatic);

/// The row as GUI and API see it: no download URL, it carries the API key.
[[nodiscard]] QCborMap indexerResultToCbor(const indexer::IndexerResult& result, const QString& expression);

struct IndexerStartResult {
    quint32 id = 0;           ///< 0 on failure
    QString error;
    bool noIndexer = false;   ///< no enabled account serves the network
};

/// Validate @p query (IMDb id to digits, something to search for) and start it on
/// every enabled account of the network (@p torrents: torznab), @p only when named.
[[nodiscard]] IndexerStartResult startIndexerSearch(indexer::IndexerQuery query, bool torrents,
                                                    const QStringList& only);

/// Where an indexer's NZB came from, for a replacement should it fail.
[[nodiscard]] usenet::UsenetOrigin indexerOrigin(const indexer::IndexerSearchList::GrabSource& source);

struct IndexerGrabRequest {
    quint32 searchId = 0;          ///< 0: a restored tab, the row comes from the grab cache
    QString resultId;
    bool force = false;            ///< add even though downloaded before
    int category = 0;
    int priority = 0;              ///< Usenet -2..2
    bool paused = false;
    QList<int> keptFiles;          ///< empty = all
    QHash<QString, QStringList> keptEntries;
    QString entryPassword;
};

struct IndexerGrabOutcome {
    enum class Target { None, Torrent, Usenet, Ed2k, Ed3k };
    Target target = Target::None;  ///< None: fetch failed or no engine
    bool ok = false;
    QString id;                    ///< torrent id, Usenet item id, MD4 or ed3k root
    QString error;
    int usenetOutcome = 3;         ///< usenet::UsenetAddOutcome; Failed
};

/// @p done runs once, later. Counts the Usenet add for the statistics.
void grabIndexerResult(const IndexerGrabRequest& request,
                       std::function<void(const IndexerGrabOutcome&)> done);

/// Validate and store the whole account list (Options › Indexers, REST API). Keys
/// already resolved. Drops caps sidecar + password flags of removed accounts.
/// Empty on success, else why. Caller re-applies the config afterwards.
[[nodiscard]] QString saveIndexerConfigs(const QList<IndexerConfig>& configs);

/// The API key stored for @p config's name, for a client that sent none. Empty when its URL
/// has another scheme, host or port now: the key goes to the address it was entered for only.
[[nodiscard]] QString storedIndexerKey(const IndexerConfig& config);

struct IndexerTestOutcome {
    bool ok = false;
    QString message;   ///< ok: server title + category count
    QString error;
};

/// Probe @p config's caps. Non-empty return: could not start, @p done never runs;
/// else @p done runs once, later.
[[nodiscard]] QString testIndexerAccount(const IndexerConfig& config,
                                         std::function<void(const IndexerTestOutcome&)> done);

} // namespace eMule
