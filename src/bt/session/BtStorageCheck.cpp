#include "session/BtStorageCheck.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/torrent_info.hpp>

#include <QDir>
#include <QFileInfo>

#include <algorithm>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

constexpr int kMaxStats = 256;   // an unplugged disk fails each fast; a big torrent stays cheap

/// bytes on disk of @p path: allocated blocks (a sparse file has fewer); -1 = not there
qint64 allocatedBytes(const QString& path)
{
#ifdef Q_OS_WIN
    const QFileInfo fi(path);
    return fi.exists() ? fi.size() : -1;
#else
    struct stat st {};
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return -1;
    return qint64(st.st_blocks) * 512;
#endif
}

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
    // shorter than the torrent: a check not finished, libtorrent goes on where it ends
    if (atp.ti && atp.ti->is_valid() && atp.have_pieces.size() < atp.ti->num_pieces())
        return false;
    return !atp.have_pieces.empty() && atp.have_pieces.none_set() && !(atp.flags & lt::torrent_flags::seed_mode)
        && resumeHadData(atp);
}

void trimUnfinishedCheck(lt::add_torrent_params& atp)
{
    const int bits = atp.have_pieces.size();
    if (bits % 8 != 0 && atp.ti && atp.ti->is_valid() && bits < atp.ti->num_pieces())
        atp.have_pieces.resize(bits - bits % 8);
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

std::vector<BtMoveFile> moveFiles(const lt::torrent_info* ti)
{
    std::vector<BtMoveFile> out;
    if (!ti || !ti->is_valid())
        return out;
    const lt::file_storage& fs = ti->layout();
    for (const lt::file_index_t f : fs.file_range()) {
        if (fs.pad_file_at(f) || fs.file_absolute_path(f))
            continue;
        out.push_back({QString::fromStdString(fs.file_path(f)), fs.file_size(f)});
    }
    return out;
}

std::vector<bool> moveTargetsPresent(const QString& to, const std::vector<BtMoveFile>& files)
{
    const QDir dir(to);
    std::vector<bool> out(files.size(), false);
    for (std::size_t i = 0; i < files.size(); ++i)
        out[i] = QFileInfo::exists(dir.filePath(files[i].path));
    return out;
}

double moveProgress(const QString& from, const QString& to, const std::vector<BtMoveFile>& files,
                    const std::vector<bool>& present)
{
    qint64 total = 0;
    for (const BtMoveFile& f : files)
        total += f.size;
    if (total <= 0)
        return 0;
    const QDir src(from);
    const QDir dst(to);
    // the newest copy: the last target there that the move made
    qint64 before = 0;
    qint64 doneBefore = 0;
    std::size_t current = files.size();
    qint64 currentAt = -1;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const bool kept = i < present.size() && present[i];
        if (!kept) {
            if (const qint64 at = allocatedBytes(dst.filePath(files[i].path)); at >= 0) {
                current = i;
                currentAt = at;
                doneBefore = before;
            }
        }
        before += files[i].size;
    }
    if (current == files.size())
        return 0;
    const BtMoveFile& f = files[current];
    // a sparse source copies its data only: share of the source's allocated bytes
    qint64 part = f.size;
    if (const qint64 srcAt = allocatedBytes(src.filePath(f.path)); srcAt > 0)
        part = qint64(double(f.size) * std::min(1.0, double(currentAt) / double(srcAt)));
    else if (srcAt < 0)
        part = f.size;   // source gone: renamed (same volume) or the move ends
    return std::clamp(double(doneBefore + part) / double(total), 0.0, 1.0);
}

} // namespace eMule::bt
