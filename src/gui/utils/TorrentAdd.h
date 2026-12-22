#pragma once

/// @file TorrentAdd.h
/// @brief Send an AddTorrentFile / AddMagnet request and say how it went.
///
/// Every BitTorrent intake path — the file dialog, a drop, a Finder open, the
/// command line, a clicked magnet, a pasted one — ends in the same reply
/// {outcome, id, message}. One place turns it into a status-bar line or a box,
/// as NzbAdd does for Usenet.

#include "IpcMessage.h"

#include <QList>
#include <QString>

#include <functional>
#include <optional>

class QWidget;

namespace eMule {

class IpcClient;

namespace gui {

/// Mirrors bt::BtAddOutcome (src/bt/BtTypes.h). The GUI never links eMule::Bt,
/// so the value arrives as an int. Values are IPC: append only.
enum class BtAddOutcome : int {
    Added = 0,
    Duplicate = 1,
    Invalid = 2,
    NotRunning = 3,
    Failed = 4,
};

/// One AddTorrentFile / AddMagnet reply, decoded.
struct BtAddReply {
    BtAddOutcome outcome = BtAddOutcome::Failed;
    QString id;
    QString detail;      ///< the daemon's English message
    bool dropped = false;///< connection lost, no verdict
};

/// Decode a reply: Result(true, {outcome,id,message}), or Error 503 = not running.
[[nodiscard]] BtAddReply decodeTorrentAddReply(const Ipc::IpcMessage& resp);

/// The user-facing sentence for @p outcome about @p title. @p detail is the
/// daemon's English message, appended for Invalid/Failed when not empty.
[[nodiscard]] QString btAddOutcomeText(BtAddOutcome outcome, const QString& title,
                                       const QString& detail = {});

/// AddTorrentFile [data, savePath, paused, i2pOnly?, stopAfterMetadata?, wantedFiles?, category?].
/// A nullopt choice: the daemon's default. @p wantedFiles: file indices to download; empty = all.
/// @p category: download category, 0 = the core's auto-category by name.
[[nodiscard]] Ipc::IpcMessage torrentFileRequest(const QByteArray& data, const QString& savePath,
                                                 bool paused, std::optional<bool> i2pOnly = std::nullopt,
                                                 std::optional<bool> stopAfterMetadata = std::nullopt,
                                                 const QList<int>& wantedFiles = {}, int category = 0);

/// AddMagnet [uri, savePath, paused, i2pOnly?, stopAfterMetadata?, null, category?].
[[nodiscard]] Ipc::IpcMessage magnetRequest(const QString& uri, const QString& savePath,
                                            bool paused, std::optional<bool> i2pOnly = std::nullopt,
                                            std::optional<bool> stopAfterMetadata = std::nullopt,
                                            int category = 0);

/// Send @p request; Added and Duplicate go to the status bar, the rest to a box
/// one event-loop turn later (never inside the reply's stack, see NzbAdd.h).
/// @p done gets whether a torrent was added, once.
void sendTorrentAdd(IpcClient* ipc, QWidget* parent, const QString& title,
                    Ipc::IpcMessage request, std::function<void(bool added)> done = {});

/// One torrent to check before adding: a magnet or a .torrent's bytes, and its name.
struct KnownTorrentItem {
    QString magnet;      ///< empty: data is a .torrent
    QByteArray data;
    QString title;
};

/// Asks the core which of @p items were removed before (GetTorrentKnownTypes, kept while
/// "remember cancelled downloads"), then the user whether to add those again; a No drops
/// only them. @p done gets the indexes to add, off the reply's stack; all of them when the
/// core has no answer. Not called when @p parent went away meanwhile.
void confirmKnownTorrents(IpcClient* ipc, QWidget* parent, const QString& boxTitle,
                          const QList<KnownTorrentItem>& items,
                          std::function<void(const QList<qsizetype>& keep)> done);

} // namespace gui
} // namespace eMule
