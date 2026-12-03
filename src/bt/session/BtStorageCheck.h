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
[[nodiscard]] bool resumeLostPieces(const libtorrent::add_torrent_params& atp);

/// Pieces of @p atp as bits; empty without a bitfield.
[[nodiscard]] QBitArray resumePieces(const libtorrent::add_torrent_params& atp);

/// @p savePath gone, or no file holding a piece of @p have exists (empty @p have: no wanted
/// file exists). @p located: files found elsewhere (index → path). No @p ti: the folder alone.
/// Blocking stat calls, a few hundred at most.
[[nodiscard]] bool storageGone(const QString& savePath, const libtorrent::torrent_info* ti, const QBitArray& have,
                               const std::vector<libtorrent::download_priority_t>& priorities,
                               const std::map<int, QString>& located = {});

} // namespace eMule::bt
