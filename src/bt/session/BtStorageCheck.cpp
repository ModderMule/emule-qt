#include "session/BtStorageCheck.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/torrent_info.hpp>

#include <QFileInfo>

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

constexpr int kMaxStats = 256;   // an unplugged disk fails each fast; a big torrent stays cheap

} // namespace

bool resumeHadData(const lt::add_torrent_params& atp)
{
    if (atp.completed_time > 0 || (atp.flags & lt::torrent_flags::seed_mode) || !atp.unfinished_pieces.empty())
        return true;
    if (!atp.have_pieces.none_set())
        return true;
    // a whole piece downloaded at least: some of it was written
    const int pieceLen = atp.ti && atp.ti->is_valid() ? atp.ti->piece_length() : 0;
    return pieceLen > 0 && atp.total_downloaded >= pieceLen;
}

bool resumeLostPieces(const lt::add_torrent_params& atp)
{
    return !atp.have_pieces.empty() && atp.have_pieces.none_set() && !(atp.flags & lt::torrent_flags::seed_mode)
        && resumeHadData(atp);
}

QBitArray resumePieces(const lt::add_torrent_params& atp)
{
    if (atp.flags & lt::torrent_flags::seed_mode) {
        const int n = atp.ti && atp.ti->is_valid() ? atp.ti->num_pieces() : 0;
        return QBitArray(n, true);
    }
    QBitArray bits(atp.have_pieces.size());
    for (int i = 0; i < bits.size(); ++i)
        bits.setBit(i, atp.have_pieces.get_bit(lt::piece_index_t(i)));
    return bits;
}

bool storageGone(const QString& savePath, const lt::torrent_info* ti, const QBitArray& have,
                 const std::vector<lt::download_priority_t>& priorities, const std::map<int, QString>& located)
{
    const bool folder = !savePath.isEmpty() && QFileInfo(savePath).isDir();
    if (!folder && located.empty())
        return true;
    if (!ti || !ti->is_valid())
        return !folder;
    const lt::file_storage& fs = ti->layout();   // renamed files: rare, the folder check still holds
    const std::string base = savePath.toStdString();
    const bool anyHave = have.count(true) > 0;
    const qint64 pieceLen = fs.piece_length();
    int looked = 0;
    for (const lt::file_index_t f : fs.file_range()) {
        if (fs.pad_file_at(f) || fs.file_size(f) == 0)
            continue;
        const int i = static_cast<int>(f);
        if (static_cast<std::size_t>(i) < priorities.size() && priorities[std::size_t(i)] == lt::dont_download)
            continue;
        if (anyHave) {
            const qint64 first = fs.file_offset(f) / pieceLen;
            const qint64 last = (fs.file_offset(f) + fs.file_size(f) - 1) / pieceLen;
            bool holds = false;
            for (qint64 p = first; p <= last && p < have.size() && !holds; ++p)
                holds = have.testBit(int(p));
            if (!holds)
                continue;
        }
        const auto at = located.find(i);
        if (at == located.end() && !folder)
            continue;   // under the gone folder
        if (QFileInfo::exists(at != located.end() ? at->second : QString::fromStdString(fs.file_path(f, base))))
            return false;
        if (++looked >= kMaxStats)
            break;
    }
    // nothing to look for: the folder is there, that is all we know
    return looked > 0 || !folder;
}

} // namespace eMule::bt
