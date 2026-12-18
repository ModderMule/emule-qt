#include "torrent/BtTorrentView.h"

#include "BtIds.h"
#include "utils/OtherFunctions.h"

#include <libtorrent/announce_entry.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/i2p_stream.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/torrent_info.hpp>

#include <algorithm>
#include <chrono>

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

BtState stateOf(const lt::torrent_status& st)
{
    if (st.errc)
        return BtState::Error;
    // a failed write (disk full, read-only): libtorrent stops downloading and only seeds
    if ((st.flags & lt::torrent_flags::upload_mode) && !st.is_finished)
        return BtState::Error;
    if (st.moving_storage)
        return BtState::Moving;
    const bool paused = (st.flags & lt::torrent_flags::paused) && !(st.flags & lt::torrent_flags::auto_managed);
    if (paused)
        return BtState::Paused;
    if (st.flags & lt::torrent_flags::paused)
        return BtState::Queued;  // auto-managed and paused: waits for a slot
    switch (st.state) {
    case lt::torrent_status::checking_files: return BtState::CheckingFiles;
    case lt::torrent_status::downloading_metadata: return BtState::DownloadingMetadata;
    case lt::torrent_status::downloading: return BtState::Downloading;
    case lt::torrent_status::finished: return BtState::Finished;
    case lt::torrent_status::seeding: return BtState::Seeding;
    case lt::torrent_status::checking_resume_data: return BtState::CheckingResume;
    }
    return BtState::Queued;
}

QString hexOf(const lt::sha1_hash& h)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.data()), static_cast<qsizetype>(h.size())).toHex());
}

QString hexOf(const lt::sha256_hash& h)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(h.data()), static_cast<qsizetype>(h.size())).toHex());
}

QString sourceOf(lt::peer_source_flags_t s)
{
    if (s & lt::peer_info::incoming)
        return QStringLiteral("incoming");
    if (s & lt::peer_info::tracker)
        return QStringLiteral("tracker");
    if (s & lt::peer_info::dht)
        return QStringLiteral("dht");
    if (s & lt::peer_info::pex)
        return QStringLiteral("pex");
    if (s & lt::peer_info::lsd)
        return QStringLiteral("lsd");
    if (s & lt::peer_info::resume_data)
        return QStringLiteral("resume");
    return {};
}

/// A libtorrent clock point → Unix seconds; 0 when never set.
qint64 unixOf(lt::time_point tp)
{
    if (tp == lt::time_point{})
        return 0;
    const auto ago = std::chrono::duration_cast<std::chrono::seconds>(lt::clock_type::now() - tp).count();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return std::max<qint64>(0, now - ago);
}

/// Transmission's peer status letters (libtransmission/peer-mgr.cc).
} // namespace

QString BtTorrentView::peerFlags(const lt::peer_info& p)
{
    QString f;
    const auto has = [&p](lt::peer_flags_t bit) { return static_cast<bool>(p.flags & bit); };
    if (has(lt::peer_info::utp_socket))
        f += QLatin1Char('T');
    if (has(lt::peer_info::optimistic_unchoke))
        f += QLatin1Char('O');
    // libtorrent: `choked` = we choke the peer, `remote_choked` = the peer chokes us.
    // Read the other way round, a seed's upload peers showed "uK" (#147)
    const bool weInterested = has(lt::peer_info::interesting);
    const bool weChokeThem = has(lt::peer_info::choked);
    const bool theyInterested = has(lt::peer_info::remote_interested);
    const bool theyChokeUs = has(lt::peer_info::remote_choked);
    if (weInterested)
        f += theyChokeUs ? QLatin1Char('d') : QLatin1Char('D');
    if (theyInterested)
        f += weChokeThem ? QLatin1Char('u') : QLatin1Char('U');
    if (!theyChokeUs && !weInterested)
        f += QLatin1Char('K');
    if (!weChokeThem && !theyInterested)
        f += QLatin1Char('?');
    if (has(lt::peer_info::rc4_encrypted) || has(lt::peer_info::plaintext_encrypted))
        f += QLatin1Char('E');
    if (has(lt::peer_info::holepunched))
        f += QLatin1Char('h');
    if (p.source & lt::peer_info::dht)
        f += QLatin1Char('H');
    else if (p.source & lt::peer_info::pex)
        f += QLatin1Char('X');
    if (!has(lt::peer_info::outgoing_connection))
        f += QLatin1Char('I');
    if (has(lt::peer_info::i2p_socket))
        f += QLatin1Char('P');
    return f;
}

QString BtTorrentView::i2pAddressOf(const lt::sha256_hash& destination)
{
    const auto* bytes = reinterpret_cast<const uint8*>(destination.data());
    return encodeBase32(std::span<const uint8>(bytes, destination.size())).toLower().remove(QLatin1Char('='))
           + QStringLiteral(".b32.i2p");
}

QString BtTorrentView::idOf(const lt::info_hash_t& hashes)
{
    BtInfoHash h;
    if (hashes.has_v1())
        h.v1 = QByteArray(reinterpret_cast<const char*>(hashes.v1.data()), static_cast<qsizetype>(hashes.v1.size()));
    if (hashes.has_v2())
        h.v2 = QByteArray(reinterpret_cast<const char*>(hashes.v2.data()), static_cast<qsizetype>(hashes.v2.size()));
    return BtIds::idOf(h);
}

BtTorrentRow BtTorrentView::row(const lt::torrent_status& st)
{
    BtTorrentRow r;
    r.id = idOf(st.info_hashes);
    r.i2p = static_cast<bool>(st.flags & lt::torrent_flags::i2p_torrent);
    r.name = QString::fromStdString(st.name);
    if (r.name.isEmpty())
        r.name = st.info_hashes.has_v1() ? hexOf(st.info_hashes.v1) : hexOf(st.info_hashes.v2);
    r.savePath = QString::fromStdString(st.save_path);
    r.state = stateOf(st);
    r.size = st.total_wanted;
    r.done = st.total_wanted_done;
    r.progress = st.progress_ppm / 1'000'000.0;
    r.rateDown = st.download_payload_rate;
    r.rateUp = st.upload_payload_rate;
    r.peers = st.num_peers - st.num_seeds;
    r.seeds = st.num_seeds;
    r.peersTotal = st.num_incomplete;
    r.seedsTotal = st.num_complete;
    r.downloaded = st.all_time_download;
    r.uploaded = st.all_time_upload;
    r.failedBytes = st.total_failed_bytes;
    if (st.errc)
        r.error = QString::fromStdString(st.errc.message());
    else if (r.state == BtState::Error)
        r.error = QStringLiteral("Cannot write to disk (full or read-only)");
    if (st.info_hashes.has_v1())
        r.hashV1 = hexOf(st.info_hashes.v1);
    if (st.info_hashes.has_v2())
        r.hashV2 = hexOf(st.info_hashes.v2);
    r.paused = (st.flags & lt::torrent_flags::paused) && !(st.flags & lt::torrent_flags::auto_managed);
    r.hasMetadata = st.has_metadata;
    r.addedAt = st.added_time;
    r.completedAt = st.completed_time;
    r.seedingSeconds = st.seeding_duration.count();
    r.finishedSeconds = st.finished_duration.count();
    r.wantedDone = st.is_finished && st.has_metadata && st.total_wanted_done > 0;
    r.queuePosition = static_cast<int>(st.queue_position);
    r.pieceMap = pieceMap(st.pieces);
    r.pieces = st.num_pieces;
    // magnet without metadata yet: torrent_info is an empty stub (piece_length asserts)
    if (auto ti = st.torrent_file.lock(); ti && ti->is_valid()) {
        r.pieceLength = ti->piece_length();
        r.numFiles = ti->num_files();
        r.isPrivate = ti->priv();
        // gone from torrent_info at ABI 100 (2.1, no deprecated functions): BtSession fills
        // them from the add parameters then
#if TORRENT_ABI_VERSION < 4
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"   // 2.1 keeps them, deprecated
#endif
        r.comment = QString::fromStdString(ti->comment());
        r.creator = QString::fromStdString(ti->creator());
        r.createdAt = static_cast<qint64>(ti->creation_date());
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#endif
    }
    r.lastActivity = std::max(unixOf(st.last_download), unixOf(st.last_upload));
    r.activeSeconds = st.active_duration.count();
    r.haveBytes = st.total_done;
    r.totalSize = st.total;
    r.availability = st.has_metadata ? static_cast<double>(st.distributed_copies) : -1.0;
    if (r.rateDown > 0 && r.size > r.done)
        r.eta = (r.size - r.done) / r.rateDown;
    return r;
}

void BtTorrentView::exactBytes(BtTorrentRow& r, const lt::torrent_status& st,
                               const std::vector<lt::download_priority_t>& priorities)
{
    const auto ti = st.torrent_file.lock();
    if (!ti || !ti->is_valid() || st.pieces.size() != ti->num_pieces())
        return;
    const lt::file_storage& fs = ti->layout();
    const qint64 pieceLen = fs.piece_length();
    qint64 total = 0;
    qint64 have = 0;
    qint64 wanted = 0;
    qint64 wantedDone = 0;
    for (lt::file_index_t f : fs.file_range()) {
        const qint64 size = fs.file_size(f);
        if (fs.pad_file_at(f) || size <= 0)
            continue;
        const qint64 begin = fs.file_offset(f);
        const qint64 end = begin + size;
        qint64 done = 0;
        for (qint64 p = begin / pieceLen; p * pieceLen < end; ++p)
            if (st.pieces.get_bit(lt::piece_index_t(static_cast<int>(p))))
                done += std::min(end, (p + 1) * pieceLen) - std::max(begin, p * pieceLen);
        const auto idx = static_cast<std::size_t>(static_cast<int>(f));
        total += size;
        have += done;
        if (idx >= priorities.size() || priorities[idx] != lt::dont_download) {
            wanted += size;
            wantedDone += done;
        }
    }
    // unfinished: libtorrent's count also has the blocks of pieces on their way
    if (wantedDone < wanted)
        wantedDone = std::clamp<qint64>(st.total_wanted_done, wantedDone, wanted);
    r.size = wanted;
    r.done = wantedDone;
    r.totalSize = total;
    r.haveBytes = have;
    // checking: progress is the check's (libtorrent)
    if (r.state != BtState::CheckingFiles && r.state != BtState::CheckingResume)
        r.progress = wanted > 0 ? double(wantedDone) / double(wanted) : 1.0;
    r.eta = r.rateDown > 0 && wanted > wantedDone ? (wanted - wantedDone) / r.rateDown : -1;
}

QList<BtFileRow> BtTorrentView::files(const lt::torrent_info& ti, const std::vector<std::int64_t>& progress,
                                      const std::vector<lt::download_priority_t>& prio,
                                      const std::vector<int>& avail)
{
    QList<BtFileRow> out;
    // no metadata yet (magnet): empty stub
    if (!ti.is_valid())
        return out;
    const lt::file_storage& fs = ti.layout();
    for (lt::file_index_t i : fs.file_range()) {
        const int idx = static_cast<int>(i);
        BtFileRow f;
        f.index = idx;
        f.path = QString::fromStdString(fs.file_path(i));
        f.path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        f.size = fs.file_size(i);
        // #310: libtorrent's block-level count (in-flight blocks over hashed pieces) can overshoot
        const std::int64_t raw = idx < static_cast<int>(progress.size()) ? progress[static_cast<std::size_t>(idx)] : 0;
        f.done = std::clamp<qint64>(raw, 0, f.size);
        f.priority = idx < static_cast<int>(prio.size()) ? static_cast<int>(static_cast<std::uint8_t>(prio[static_cast<std::size_t>(idx)])) : 4;
        f.pad = fs.pad_file_at(i);
        f.availability = fileAvailability(fs, i, avail);
        out.append(f);
    }
    return out;
}

QList<BtPeerRow> BtTorrentView::peers(const std::vector<lt::peer_info>& list)
{
    QList<BtPeerRow> out;
    for (const auto& p : list) {
        // no half-open attempts: the same peers num_peers counts
        if (p.flags & lt::peer_info::connecting)
            continue;
        BtPeerRow r;
        r.i2p = static_cast<bool>(p.flags & lt::peer_info::i2p_socket);
        if (r.i2p) {
            // no IP: the destination hash is the address (and the row key in the GUI)
            r.address = i2pAddressOf(p.i2p_destination());
        } else {
            const auto ep = p.remote_endpoint();
            const auto addr = ep.address();
            r.address = addr.is_v6() ? QStringLiteral("[%1]:%2").arg(QString::fromStdString(addr.to_string())).arg(ep.port())
                                     : QStringLiteral("%1:%2").arg(QString::fromStdString(addr.to_string())).arg(ep.port());
        }
        r.client = QString::fromStdString(p.client);
        r.progress = static_cast<double>(p.progress);
        r.rateDown = p.payload_down_speed;
        r.rateUp = p.payload_up_speed;
        r.downloaded = p.total_download;
        r.uploaded = p.total_upload;
        r.seed = static_cast<bool>(p.flags & lt::peer_info::seed);
        r.encrypted = static_cast<bool>(p.flags & (lt::peer_info::rc4_encrypted | lt::peer_info::plaintext_encrypted));
        r.utp = static_cast<bool>(p.flags & lt::peer_info::utp_socket);
        r.source = sourceOf(p.source);
        r.flags = peerFlags(p);
        if (const int n = p.pieces.size(); n > 0) {
            r.have = QByteArray((n + 7) / 8, '\0');
            for (int i = 0; i < n; ++i)
                if (p.pieces.get_bit(lt::piece_index_t{i}))
                    r.have[i / 8] = static_cast<char>(static_cast<std::uint8_t>(r.have[i / 8]) | (1u << (i % 8)));
        }
        out.append(r);
    }
    return out;
}

BtTorrentPreview BtTorrentView::preview(const lt::add_torrent_params& atp)
{
    BtTorrentPreview p;
    p.comment = QString::fromStdString(atp.comment);
    p.creator = QString::fromStdString(atp.created_by);
    p.createdAt = static_cast<qint64>(atp.creation_date);
    for (std::size_t i = 0; i < atp.trackers.size(); ++i) {
        BtTrackerRow t;
        t.url = QString::fromStdString(atp.trackers[i]);
        t.tier = i < atp.tracker_tiers.size() ? atp.tracker_tiers[i] : 0;
        p.trackers.append(t);
    }
    for (const auto& url : atp.url_seeds)
        p.webSeeds.append(QString::fromStdString(url));

    const auto& ti = atp.ti;
    if (!ti)
        return p;
    p.id = idOf(ti->info_hashes());
    p.name = QString::fromStdString(ti->name());
    if (ti->info_hashes().has_v1())
        p.hashV1 = hexOf(ti->info_hashes().v1);
    if (ti->info_hashes().has_v2())
        p.hashV2 = hexOf(ti->info_hashes().v2);
    p.totalSize = ti->total_size();
    p.pieceLength = ti->piece_length();
    p.pieces = ti->num_pieces();
    p.isPrivate = ti->priv();
#if TORRENT_ABI_VERSION < 4
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"   // 2.1 keeps them, deprecated
#endif
    // older libtorrent leaves them in torrent_info, not the add parameters
    if (p.comment.isEmpty())
        p.comment = QString::fromStdString(ti->comment());
    if (p.creator.isEmpty())
        p.creator = QString::fromStdString(ti->creator());
    if (p.createdAt == 0)
        p.createdAt = static_cast<qint64>(ti->creation_date());
    if (p.trackers.isEmpty())
        for (const auto& a : ti->trackers()) {
            BtTrackerRow t;
            t.url = QString::fromStdString(a.url);
            t.tier = a.tier;
            p.trackers.append(t);
        }
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#endif
    const lt::file_storage& fs = ti->layout();
    for (lt::file_index_t i : fs.file_range()) {
        BtFileRow f;
        f.index = static_cast<int>(i);
        f.path = QString::fromStdString(fs.file_path(i));
        f.path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        f.size = fs.file_size(i);
        f.pad = fs.pad_file_at(i);
        p.files.append(f);
    }
    return p;
}

QList<BtTrackerRow> BtTorrentView::trackers(const std::vector<lt::announce_entry>& list)
{
    QList<BtTrackerRow> out;
    const auto now = lt::clock_type::now();
    for (const auto& a : list) {
        BtTrackerRow r;
        r.url = QString::fromStdString(a.url);
        r.tier = a.tier;
        QString error;
        // an endpoint on a local-only interface (docker, VPN, link-local) skips every
        // public tracker: count it only when no endpoint got further (#144)
        const auto skippedOnly = [](const lt::announce_endpoint& ep) {
            return std::ranges::all_of(ep.info_hashes, [](const lt::announce_infohash& ih) {
                return ih.last_error == lt::errors::announce_skipped;
            });
        };
        const bool allSkipped = std::ranges::all_of(a.endpoints, skippedOnly);
        // one entry per local address and hash: working if any of them works
        for (const auto& ep : a.endpoints) {
            if (!allSkipped && skippedOnly(ep))
                continue;
            for (const auto& ih : ep.info_hashes) {
                if (!ih.message.empty() && r.message.isEmpty())
                    r.message = QString::fromStdString(ih.message);
                if (ih.last_error)
                    error = errorText(ih.last_error);
                else if (ih.fails == 0 && !ih.updating && ih.start_sent)
                    r.working = true;
                r.seeds = std::max(r.seeds, ih.scrape_complete);
                r.peers = std::max(r.peers, ih.scrape_incomplete);
                r.downloaded = std::max(r.downloaded, ih.scrape_downloaded);
                r.updating = r.updating || ih.updating;
                r.fails = std::max(r.fails, static_cast<int>(ih.fails));
                if (ih.next_announce > now) {
                    const qint64 in = std::chrono::duration_cast<std::chrono::seconds>(ih.next_announce - now).count();
                    r.nextAnnounce = r.nextAnnounce < 0 ? in : std::min(r.nextAnnounce, in);
                }
            }
        }
        if (!r.working && !error.isEmpty()) {
            r.hasError = true;
            r.message = error;
        }
        out.append(r);
    }
    return out;
}

QByteArray BtTorrentView::availabilityMap(const std::vector<int>& avail, int buckets)
{
    const int n = static_cast<int>(avail.size());
    if (n <= 0 || buckets <= 0)
        return {};
    const int count = std::min(n, buckets);
    QByteArray out(count, '\0');
    for (int b = 0; b < count; ++b) {
        const int from = static_cast<int>(static_cast<qint64>(b) * n / count);
        const int to = std::max(from + 1, static_cast<int>(static_cast<qint64>(b + 1) * n / count));
        // the rarest piece of the bucket
        int least = avail[static_cast<std::size_t>(from)];
        for (int i = from + 1; i < to; ++i)
            least = std::min(least, avail[static_cast<std::size_t>(i)]);
        out[b] = static_cast<char>(std::clamp(least, 0, 255));
    }
    return out;
}

QString BtTorrentView::errorText(const lt::error_code& ec)
{
    const QString text = QString::fromStdString(ec.message());
    if (ec.category() != lt::i2p_category())
        return text;
    // i2pd answers INVALID_KEY both for a name not in its address book and for a known
    // name whose lease set lookup failed (fresh router, tracker offline). Report 38, #168;
    // BtSession re-asks these
    switch (ec.value()) {
    case lt::i2p_error::invalid_key:
    case lt::i2p_error::key_not_found:
        return QStringLiteral("I2P tracker not reachable: tracker offline, name not in the router's address book, "
                              "or router still starting (%1)").arg(text);
    case lt::i2p_error::cant_reach_peer:
        return QStringLiteral("I2P tracker offline (%1)").arg(text);
    default:
        return text;
    }
}

QByteArray BtTorrentView::pieceMap(const lt::typed_bitfield<lt::piece_index_t>& pieces, int buckets)
{
    const int n = pieces.size();
    if (n <= 0 || buckets <= 0)
        return {};
    const int count = std::min(n, buckets);
    QByteArray out(count, '\0');
    for (int b = 0; b < count; ++b) {
        const int from = static_cast<int>(static_cast<qint64>(b) * n / count);
        const int to = static_cast<int>(static_cast<qint64>(b + 1) * n / count);
        int have = 0;
        for (int i = from; i < to; ++i)
            if (pieces.get_bit(lt::piece_index_t{i}))
                ++have;
        out[b] = static_cast<char>(to > from ? have * 255 / (to - from) : 0);
    }
    return out;
}

QByteArray BtTorrentView::lackMap(const lt::typed_bitfield<lt::piece_index_t>& have, const std::vector<int>& avail,
                                  int buckets)
{
    const int n = have.size();
    if (n <= 0 || buckets <= 0 || static_cast<int>(avail.size()) != n)
        return {};
    const int count = std::min(n, buckets);   // the buckets of pieceMap()
    QByteArray out(count, '\0');
    bool any = false;
    for (int b = 0; b < count; ++b) {
        const int from = static_cast<int>(static_cast<qint64>(b) * n / count);
        const int to = static_cast<int>(static_cast<qint64>(b + 1) * n / count);
        int missing = 0;
        int lacking = 0;
        for (int i = from; i < to; ++i) {
            if (have.get_bit(lt::piece_index_t{i}))
                continue;
            ++missing;
            lacking += avail[static_cast<std::size_t>(i)] <= 0 ? 1 : 0;
        }
        if (lacking > 0 && lacking * 2 >= missing) {
            out[b] = 1;
            any = true;
        }
    }
    return any ? out : QByteArray();
}

bool BtTorrentView::fileLacks(const lt::file_storage& fs, lt::file_index_t file, const QBitArray& have,
                              const std::vector<int>& avail)
{
    if (fs.file_size(file) <= 0 || avail.empty() || have.size() != static_cast<qsizetype>(avail.size()))
        return false;
    const int from = static_cast<int>(fs.map_file(file, 0, 1).piece);
    const int to = static_cast<int>(fs.map_file(file, fs.file_size(file) - 1, 1).piece);
    for (int p = from; p <= to && p < static_cast<int>(avail.size()); ++p)
        if (!have.testBit(p) && avail[static_cast<std::size_t>(p)] <= 0)
            return true;
    return false;
}

void BtTorrentView::filePieces(BtFileRow& f, const lt::file_storage& fs, const QBitArray& have,
                               const std::vector<int>& avail)
{
    if (f.size <= 0 || have.size() != fs.num_pieces())
        return;
    const lt::file_index_t file{f.index};
    const int from = static_cast<int>(fs.map_file(file, 0, 1).piece);
    const int to = static_cast<int>(fs.map_file(file, f.size - 1, 1).piece);
    lt::typed_bitfield<lt::piece_index_t> own(to - from + 1, false);
    for (int p = from; p <= to; ++p)
        if (have.testBit(p))
            own.set_bit(lt::piece_index_t{p - from});
    f.pieceMap = pieceMap(own);
    if (static_cast<qsizetype>(avail.size()) == have.size())
        f.lackMap = lackMap(own, {avail.begin() + from, avail.begin() + to + 1});
}

double BtTorrentView::fileAvailability(const lt::file_storage& fs, lt::file_index_t file,
                                       const std::vector<int>& avail)
{
    // as qBittorrent: pieces of the file some peer has / pieces of the file
    if (avail.empty())
        return -1.0;   // seeding: libtorrent keeps no counts
    if (fs.file_size(file) <= 0)
        return 1.0;    // no pieces: available by default
    const lt::peer_request first = fs.map_file(file, 0, 1);
    const lt::peer_request last = fs.map_file(file, fs.file_size(file) - 1, 1);
    const int from = static_cast<int>(first.piece);
    const int to = std::min(static_cast<int>(last.piece), static_cast<int>(avail.size()) - 1);
    if (to < from)
        return -1.0;
    int have = 0;
    for (int p = from; p <= to; ++p)
        have += avail[static_cast<std::size_t>(p)] > 0 ? 1 : 0;
    return static_cast<double>(have) / (to - from + 1);
}

} // namespace eMule::bt
