#pragma once

/// @file BtStorageCheck.h
/// @brief A torrent's save folder gone (external disk unplugged, share offline). libtorrent
/// then checks the missing files, finds no piece and its next resume data has none: a whole
/// torrent downloaded again once the disk is back. Held instead until it is back.

#include <libtorrent/fwd.hpp>
#include <libtorrent/download_priority.hpp>

#include <QBitArray>
#include <QString>

#include <map>
#include <vector>

namespace eMule::bt {

/// Resume data of a torrent with something on disk: a piece, or it once finished/downloaded.
[[nodiscard]] bool resumeHadData(const libtorrent::add_torrent_params& atp);

/// Resume data with pieces wiped: an all-zero bitfield of a torrent that had data. Cleared,
/// libtorrent checks the files on disk again (no resume data + any file = full check).
/// Not the short bitfield of an unfinished check: that one goes on.
[[nodiscard]] bool resumeLostPieces(const libtorrent::add_torrent_params& atp);

/// Before writing resume data: the bitfield of an unfinished check cut to whole bytes. The file
/// has no bit count, libtorrent reads it rounded up and skips up to 7 pieces never checked.
void trimUnfinishedCheck(libtorrent::add_torrent_params& atp);

/// Pieces of @p atp as bits; empty without a bitfield.
[[nodiscard]] QBitArray resumePieces(const libtorrent::add_torrent_params& atp);

/// @p savePath gone, or no file holding a piece of @p have exists (empty @p have: no wanted
/// file exists). @p located: files found elsewhere (index → path). No @p ti: the folder alone.
/// @p root: the torrent's renamed root (BtRoots). Blocking stat calls, a few hundred at most.
[[nodiscard]] bool storageGone(const QString& savePath, const libtorrent::torrent_info* ti, const QBitArray& have,
                               const std::vector<libtorrent::download_priority_t>& priorities,
                               const std::map<int, QString>& located = {}, const QString& root = {});

/// One file of a move_storage(), in libtorrent's copy order. Pad and absolute files left out.
struct BtMoveFile {
    QString path;    ///< relative to the save folder
    qint64 size = 0;
};

/// The files a move of @p ti copies, in order; empty without metadata.
[[nodiscard]] std::vector<BtMoveFile> moveFiles(const libtorrent::torrent_info* ti, const QString& root = {});

/// Which of @p files are at @p to already: dont_replace keeps them, they are no progress.
/// Blocking stat calls.
[[nodiscard]] std::vector<bool> moveTargetsPresent(const QString& to, const std::vector<BtMoveFile>& files);

/// Share 0..1 of a move from @p from to @p to done. libtorrent copies file by file in order
/// (across volumes) and deletes the sources only at the end: files before the last one
/// started at @p to are done, that one by its allocated bytes. @p present: moveTargetsPresent()
/// at the start. Blocking stat calls.
[[nodiscard]] double moveProgress(const QString& from, const QString& to, const std::vector<BtMoveFile>& files,
                                  const std::vector<bool>& present);

} // namespace eMule::bt
