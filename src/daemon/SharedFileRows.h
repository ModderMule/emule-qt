#pragma once

/// @file SharedFileRows.h
/// @brief One shared-files row as the GUI gets it — in the list reply and in a push.

#include "SharedFileOrigins.h"

#include "files/KnownFileList.h"
#include "files/SharedFileList.h"

#include <QCborMap>
#include <QString>

#include <functional>
#include <unordered_map>

namespace eMule {

class KnownFile;

/// What the upload queue holds for one file.
struct SharedFileLoad {
    int queuedClients = 0;
    qint64 uploadDataRate = 0;
};

/// Per requested file, from one pass over the waiting and the upload list.
[[nodiscard]] std::unordered_map<MD4Key, SharedFileLoad> sharedFileLoads();
/// The same for a single file.
[[nodiscard]] SharedFileLoad sharedFileLoad(const uint8* fileHash);

/// Set by the daemon, which holds the landed lists; main thread only. @p hash: the
/// file's MD4, empty for a browsed file that is not shared.
using SharedFileOriginSource = std::function<SharedFileOrigins::Origins(const QString& filePath, const QByteArray& hash)>;
void setSharedFileOriginSource(SharedFileOriginSource source);
/// Adds the networks the file came from to @p row, shared or browsed: "torrents"
/// (#212, the ones that cover it now: [[id, name], ...]), "torrent", "usenet",
/// "hoster"; absent keys read as no.
void insertSharedFileOrigin(QCborMap& row, const QString& filePath, const QByteArray& hash);

/// The source counts PowerShare goes by: "completeEstimate", "localComplete" (requesters'
/// word), "serverComplete" of "serverSources", "kadSources", "ed3kSources", and the
/// requesters with only some parts, "partialPeers" and "ed3kPartialPeers". Absent: unknown,
/// or too old to count. Walks the file's requesters.
[[nodiscard]] QCborMap powerShareSourceCounts(const KnownFile& kf);

/// The row of a shared file, or of a part file with data that is not shared yet.
[[nodiscard]] QCborMap sharedFileRow(KnownFile* kf, const SharedFileList::ShareRules& rules,
                                     const SharedFileLoad& load);

/// What a phone shows of the shared files (GetSharedFiles with a query)
struct SharedFilesQuery {
    QStringList words;    ///< all in the name, any case
    QString type;         ///< fileTypeMatches filter, empty all
    qint64 offset = 0;
    qint64 limit = 100;
};
/// A window of @p files that match, by name: {files: [slim row], matched}. Slim: hash,
/// fileName, fileSize, uploadingClients, uploadDataRate, and where set isPartFile, ed3kOnly.
[[nodiscard]] QCborMap sharedFilesWindow(std::vector<KnownFile*> files, const SharedFilesQuery& query,
                                         const std::unordered_map<MD4Key, SharedFileLoad>& loads);

} // namespace eMule
