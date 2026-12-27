#pragma once

/// @file ApiBackend.h
/// @brief What the REST API needs from the daemon and core cannot reach itself.
///
/// The log ring, the category store (it renumbers Usenet and feed entries too),
/// the preference setters, shutdown and restart all live in the daemon. Same seam as
/// UsenetWebBackend: core declares it, DaemonApp installs the implementation.

#include "app/CoreOps.h"
#include "portmap/PortMapTypes.h"
#include "prefs/PreferenceSchema.h"
#include "utils/Types.h"

#include <QCborMap>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

class ApiBackend {
public:
    virtual ~ApiBackend() = default;

    struct LogRecord {
        qint64 id = 0;          ///< rises by one per record; restarts with the daemon
        QString category;
        int severity = 0;       ///< QtMsgType
        QString message;
        qint64 timestamp = 0;   ///< unix seconds
    };

    /// Records with an id above @p sinceId, oldest first.
    [[nodiscard]] virtual QList<LogRecord> logs(qint64 sinceId) const = 0;

    /// Download categories, index order; entry 0 is the default category.
    [[nodiscard]] virtual QJsonArray categories() const = 0;

    /// Replaces the list. An entry carrying `oldIndex` is an existing category
    /// (moved or edited); one without is new; a missing old index was deleted.
    virtual ops::Status setCategories(const QJsonArray& categories) = 0;

    struct PrefApplyReport {
        ops::Status status;
        PortApplyResult ports = PortApplyResult::Unchanged;   ///< what became of a port change
        BindApplyResult network = BindApplyResult::Unchanged;   ///< what a bindAddress change did
        uint16 tcpPort = 0;   ///< listening now; 0 = closed
        uint16 udpPort = 0;
    };

    /// Stores @p changes exactly as a GUI save does, side effects included.
    virtual PrefApplyReport applyPreferences(const PrefChanges& changes) = 0;

    /// Server Info lines above @p sinceId as {id, kind, text}, oldest first.
    [[nodiscard]] virtual QJsonArray serverMessages(qint64 sinceId) const { Q_UNUSED(sinceId); return {}; }

    /// Adds what only the daemon knows to the stats snapshot: the ed3k nodes in
    /// knownClients and clientSoftwareStats, as GetStats does.
    virtual void addToStats(QCborMap& stats) const { Q_UNUSED(stats); }

    /// An eD2K friend took the one friend slot both networks share.
    virtual void clearEd3kFriendSlot() {}

    /// "Move to folder" of one download. @p network: ed2k, ed3k, torrent, usenet or hoster.
    /// Empty: taken, the copy runs in the background; else why not.
    virtual QString moveDownload(const QString& network, const QString& id, const QString& folder)
    {
        Q_UNUSED(network) Q_UNUSED(id) Q_UNUSED(folder)
        return QStringLiteral("Not available");
    }

    /// SearchFile::KnownType of each key, in order: eD2K hash (32 hex), ed3k root (64 hex) or
    /// torrent id (bt:v1:/bt:v2: + upper-case hex). Removed ones by the cancelled/history files.
    [[nodiscard]] virtual QList<int> knownTypes(const QStringList& keys) const { Q_UNUSED(keys) return {}; }

    /// A shared file was deleted from disk: torrents holding it must not fetch it again.
    virtual void sharedFileDeleted(const QString& path) { Q_UNUSED(path); }

    /// Quits the daemon once the reply is out.
    virtual void requestShutdown() = 0;
    /// Quits once the reply is out, then starts again with the same arguments.
    virtual void requestRestart() = 0;
};

} // namespace eMule
