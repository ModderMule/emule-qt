#pragma once

/// @file IndexerBlend.h
/// @brief The configured indexers' answers as rows of an "All Networks" search.
///
/// Runs newznab / torznab searches in theIndexerSearchList and adds their rows to the
/// search list as meta rows (torrent or Usenet), marked with the indexer row they are of
/// (SearchFile::MetaInfo::indexerResult). fetchMetaRow() gets their file from the indexer.

#include "IndexerQuery.h"
#include "IndexerResult.h"
#include "search/SearchParams.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>

namespace eMule {

class SearchFile;

/// @p params asked of an indexer; nullopt: nothing an indexer could answer (a file type
/// it has no category for, OR and brackets). @p exclude gets the NOT words: no newznab parameter.
[[nodiscard]] std::optional<indexer::IndexerQuery> indexerQueryFor(const SearchParams& params, bool torrents,
                                                                   QStringList& exclude);

/// An indexer row as a search row; null: not of the asked network, or no name.
[[nodiscard]] std::unique_ptr<SearchFile> searchFileFromIndexerResult(const indexer::IndexerResult& r, bool torrents,
                                                                      const SearchParams& params);

class IndexerBlend : public QObject {
    Q_OBJECT

public:
    explicit IndexerBlend(QObject* parent = nullptr);

    /// An enabled account answers a network @p params asks for (blendMeta).
    [[nodiscard]] static bool available(const SearchParams& params);

    /// Ask the accounts of the networks in params.blendMeta. False: none was asked.
    bool start(uint32 searchID, const SearchParams& params);
    /// Stop asking; the rows stay and can still be fetched.
    void stop(uint32 searchID);

    /// The indexer search that holds @p resultId for @p searchID; 0: gone, the grab cache may know it.
    [[nodiscard]] quint32 indexerSearchOf(uint32 searchID, const QString& resultId) const;

signals:
    /// Every account answered. @p error: those that failed.
    void finished(uint32 searchID, const QString& error);

private:
    struct Run {
        uint32 searchID = 0;
        bool torrents = false;
        bool done = false;
        QStringList exclude;
        QString error;
        SearchParams params;
    };

    void onResults(quint32 id, const QList<indexer::IndexerResult>& rows);
    void onFinished(quint32 id, const QString& error);
    /// Drop the indexer searches of closed tabs.
    void prune();

    QHash<quint32, Run> m_runs;   ///< by indexer search id
};

} // namespace eMule
