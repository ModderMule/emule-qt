#include "session/BtJoinDiskIo.h"

#include <libtorrent/alert_types.hpp>
#include <libtorrent/pread_disk_io.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/torrent_info.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>
#include <thread>

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

/// A digest that is not the one computed: every bit flipped.
template <class Hash>
Hash spoiled(Hash h)
{
    for (auto& b : h)
        b = static_cast<std::uint8_t>(~b);
    return h;
}

/// Read size for a piece handed to the hook: libtorrent's block.
constexpr int kReadBlock = 16 * 1024;

using Kind = BtDiskJobs::Kind;

/// @p handler with the job open until libtorrent frees it: after the call, and after the
/// job let go of its storage (a part file's index is saved at its end at the latest).
template <class... Args>
std::function<void(Args...)> counted(BtDiskJobs::Token token, std::function<void(Args...)> handler)
{
    return [token = std::move(token), handler = std::move(handler)](Args... args) {
        if (handler)
            handler(std::forward<Args>(args)...);
    };
}

/// A file left out: its blocks in shared pieces go to the part file. Pad files always are.
template <class Priorities>
bool leavesFilesOut(const Priorities& prio, const lt::file_storage* files)
{
    for (const lt::file_index_t i : prio.range()) {
        if (prio[i] == lt::dont_download && !(files && i < files->end_file() && files->pad_file_at(i)))
            return true;
    }
    return false;
}

} // namespace

struct BtJoinDiskIo::Pending {
    std::function<void(lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const&)> handler;
    lt::span<lt::sha256_hash> v2;
    lt::piece_index_t piece;
    lt::sha1_hash hash;

    void finish(bool spoil)
    {
        if (spoil)
            for (auto& block : v2)
                block = spoiled(block);
        handler(piece, spoil ? spoiled(hash) : hash, lt::storage_error{});
    }
};

/// The one answer of a hook, from any thread. Dropped unanswered: libtorrent's own verdict.
class BtJoinDiskIo::Verdict {
public:
    Verdict(std::shared_ptr<Ready> ready, std::uint64_t id) : m_ready(std::move(ready)), m_id(id) {}
    ~Verdict() { give(false); }
    Verdict(const Verdict&) = delete;
    Verdict& operator=(const Verdict&) = delete;

    void give(bool spoil)
    {
        if (m_given.exchange(true))
            return;
        if (m_inside && std::this_thread::get_id() == m_caller) {
            // still on libtorrent's thread inside its handler
            m_ready->finish(m_id, spoil);
            return;
        }
        std::function<void()> wake;
        {
            std::scoped_lock lock(m_ready->mutex);
            if (!m_ready->alive)
                return;
            m_ready->verdicts.emplace_back(m_id, spoil);
            if (!m_ready->wakeAsked && m_ready->wake) {
                m_ready->wakeAsked = true;
                wake = m_ready->wake;
            }
        }
        // outside the lock: the wake may run pump() in place (dispatch on its thread)
        if (wake)
            wake();
    }
    /// The hook returned: verdicts are late from here
    void setLate() { m_inside = false; }

private:
    const std::shared_ptr<Ready> m_ready;
    const std::uint64_t m_id;
    const std::thread::id m_caller = std::this_thread::get_id();
    std::atomic<bool> m_inside{true};
    std::atomic<bool> m_given{false};
};

void BtJoinDiskIo::Ready::finish(std::uint64_t id, bool spoil)
{
    std::shared_ptr<Pending> job;
    {
        std::scoped_lock lock(mutex);
        if (auto node = pending.extract(id))
            job = std::move(node.mapped());
    }
    // outside the lock: libtorrent may hash the next piece in here
    if (job)
        job->finish(spoil);
}

void BtJoinDiskIo::Ready::close()
{
    std::map<std::uint64_t, std::shared_ptr<Pending>> jobs;
    {
        std::scoped_lock lock(mutex);
        alive = false;
        verdicts.clear();
        jobs.swap(pending);
    }
    // freed outside the lock: the last one takes its torrent along
}

/// Hands late verdicts back on libtorrent's network thread: at the tick, and on the
/// dht_stats_alert a wake asked for (BtJoinDiskIo::setWake).
class Pump final : public lt::plugin {
public:
    Pump(std::function<BtJoinDiskIo*()> io, std::function<void()> ending) : m_io(std::move(io)), m_ending(std::move(ending)) {}
    lt::feature_flags_t implemented_features() override { return tick_feature | alert_feature; }
    void on_tick() override
    {
        m_network = std::this_thread::get_id();
        if (BtJoinDiskIo* io = m_io())
            io->pump();
    }
    // Inside emplace_alert (its lock held). Only this alert: post_dht_stats posts it from
    // a top-level call, so the hash handlers run on no half-done torrent state. The last
    // alert plugin: the queue may grow under the loop that called us
    void on_alert(lt::alert const* a) override
    {
        if (!lt::alert_cast<lt::dht_stats_alert>(a) || m_network.load() != std::this_thread::get_id())
            return;
        if (BtJoinDiskIo* io = m_io())
            io->pump();
    }

    // before libtorrent stops the torrents. The disk I/O's abort() comes too late: it waits
    // for the peers, and a hung read holds one
    void abort() override
    {
        if (m_ending)
            m_ending();
    }

private:
    std::function<BtJoinDiskIo*()> m_io;
    std::function<void()> m_ending;
    std::atomic<std::thread::id> m_network{};   ///< set at the first tick
};

BtJoinDiskIo::BtJoinDiskIo(std::unique_ptr<lt::disk_interface> inner)
    : m_inner(std::move(inner))
{
}

BtJoinDiskIo::~BtJoinDiskIo()
{
    m_ready->close();
    // inner holders first: they call back into m_inner
    std::scoped_lock lock(m_mutex);
    m_hooks.clear();
    m_hashOf.clear();
    m_filesOf.clear();
    m_holders.clear();
}

lt::disk_io_constructor_type BtJoinDiskIo::constructor(std::function<void(BtJoinDiskIo*)> made)
{
    return [made = std::move(made)](lt::io_context& ioc, lt::settings_interface const& sett, lt::counters& cnt) -> std::unique_ptr<lt::disk_interface> {
        auto io = std::make_unique<BtJoinDiskIo>(lt::pread_disk_io_constructor(ioc, sett, cnt));
        if (made)
            made(io.get());
        return io;
    };
}

std::shared_ptr<lt::plugin> BtJoinDiskIo::pumpPlugin(std::function<BtJoinDiskIo*()> io, std::function<void()> ending)
{
    return std::make_shared<Pump>(std::move(io), std::move(ending));
}

void BtJoinDiskIo::pump()
{
    const auto ready = m_ready;
    std::vector<std::pair<std::uint64_t, bool>> verdicts;
    {
        std::scoped_lock lock(ready->mutex);
        verdicts.swap(ready->verdicts);
        ready->wakeAsked = false;
    }
    for (const auto& [id, spoil] : verdicts)
        ready->finish(id, spoil);
}

void BtJoinDiskIo::setWake(std::function<void()> wake)
{
    std::scoped_lock lock(m_ready->mutex);
    m_ready->wake = std::move(wake);
}

void BtJoinDiskIo::attach(const lt::info_hash_t& torrent, std::shared_ptr<BtJoinHook> hook)
{
    std::scoped_lock lock(m_mutex);
    m_hooks[torrent.get_best()] = std::move(hook);
}

void BtJoinDiskIo::detach(const lt::info_hash_t& torrent)
{
    std::scoped_lock lock(m_mutex);
    m_hooks.erase(torrent.get_best());
}

bool BtJoinDiskIo::attached(const lt::info_hash_t& torrent) const
{
    std::scoped_lock lock(m_mutex);
    return m_hooks.contains(torrent.get_best());
}

lt::storage_holder BtJoinDiskIo::new_torrent(lt::storage_params const& p, std::shared_ptr<void> const& torrent)
{
    // both are lt::torrent's own (torrent::construct_storage): its torrent_info, and its
    // m_renamed_files, no const object. Changed here the torrent, its resume data and the
    // storage agree; rename_file() would come after the check of the other torrent's files
    if (m_placer && torrent)
        m_placer(*std::static_pointer_cast<lt::torrent_info>(torrent), std::string_view(p.path.data(), p.path.size()),
                 const_cast<lt::renamed_files&>(p.renamed_files));
    lt::storage_holder inner = m_inner->new_torrent(p, torrent);
    if (!inner)
        return {};
    const lt::storage_index_t idx = inner;
    std::scoped_lock lock(m_mutex);
    m_holders.insert_or_assign(idx, std::move(inner));
    m_hashOf.insert_or_assign(idx, p.info_hash);
    m_filesOf.insert_or_assign(idx, &p.files);
    const auto place = m_jobs->addPlace(std::string(p.path));
    if (leavesFilesOut(p.priorities, &p.files))
        place->setPartFile();
    m_places.insert_or_assign(idx, place);
    return lt::storage_holder(idx, *this);
}

void BtJoinDiskIo::remove_torrent(lt::storage_index_t storage)
{
    lt::storage_holder inner;
    {
        std::scoped_lock lock(m_mutex);
        m_hashOf.erase(storage);
        m_filesOf.erase(storage);
        if (auto it = m_places.find(storage); it != m_places.end()) {
            it->second->setStopped();
            m_places.erase(it);
        }
        if (auto it = m_holders.find(storage); it != m_holders.end()) {
            inner = std::move(it->second);
            m_holders.erase(it);
        }
    }
    // dropped outside the lock: it calls m_inner->remove_torrent
}

void BtJoinDiskIo::async_read(lt::storage_index_t storage, lt::peer_request const& r,
                              std::function<void(lt::disk_buffer_holder, lt::storage_error const&)> handler, lt::disk_job_flags_t flags)
{
    m_inner->async_read(storage, r, counted(BtDiskJobs::begin(placeOf(storage), Kind::Read), std::move(handler)), flags);
}

bool BtJoinDiskIo::async_write(lt::storage_index_t storage, lt::peer_request const& r, char const* buf, std::shared_ptr<lt::disk_observer> o,
                               std::function<void(lt::storage_error const&)> handler, lt::disk_job_flags_t flags)
{
    const auto place = placeOf(storage);
    if (place)
        place->noteWrite();
    return m_inner->async_write(storage, r, buf, std::move(o), counted(BtDiskJobs::begin(place, Kind::Write), std::move(handler)), flags);
}

void BtJoinDiskIo::async_hash(lt::storage_index_t storage, lt::piece_index_t piece, lt::span<lt::sha256_hash> v2, lt::disk_job_flags_t flags,
                              std::function<void(lt::piece_index_t, lt::sha1_hash const&, lt::storage_error const&)> handler)
{
    handler = counted(BtDiskJobs::begin(placeOf(storage), Kind::Hash), std::move(handler));
    auto hook = hookOf(storage);
    if (!hook || !hook->judges()) {
        m_inner->async_hash(storage, piece, v2, flags, std::move(handler));
        return;
    }
    int pieceSize = 0;
    {
        std::scoped_lock lock(m_mutex);
        if (auto it = m_filesOf.find(storage); it != m_filesOf.end())
            pieceSize = it->second->piece_size(piece);
    }
    // v2 is the torrent's buffer and stays valid until the handler ran
    m_inner->async_hash(storage, piece, v2, flags,
                        [this, storage, pieceSize, flags, hook, v2, handler = std::move(handler)](
                            lt::piece_index_t p, lt::sha1_hash const& h, lt::storage_error const& err) mutable {
                            if (err || pieceSize <= 0) {
                                handler(p, h, err);
                                return;
                            }
                            // the hook judges the bytes: read them first (still on this thread)
                            readForHook(storage, pieceSize, hook, std::make_shared<Pending>(Pending{std::move(handler), v2, p, h}), flags);
                        });
}

void BtJoinDiskIo::async_hash2(lt::storage_index_t storage, lt::piece_index_t piece, int offset, lt::disk_job_flags_t flags,
                               std::function<void(lt::piece_index_t, lt::sha256_hash const&, lt::storage_error const&)> handler)
{
    // one v2 block, asked for hash requests of peers: the piece verdict is async_hash's
    m_inner->async_hash2(storage, piece, offset, flags, counted(BtDiskJobs::begin(placeOf(storage), Kind::Hash), std::move(handler)));
}

void BtJoinDiskIo::async_move_storage(lt::storage_index_t storage, std::string p, lt::move_flags_t flags,
                                      std::function<void(lt::status_t, std::string const&, lt::storage_error const&)> handler)
{
    m_inner->async_move_storage(storage, std::move(p), flags, counted(BtDiskJobs::begin(placeOf(storage), Kind::Move), std::move(handler)));
}

void BtJoinDiskIo::async_release_files(lt::storage_index_t storage, std::function<void()> handler)
{
    const auto place = placeOf(storage);
    m_inner->async_release_files(storage, counted(BtDiskJobs::begin(place, place ? place->closeKind() : Kind::Close), std::move(handler)));
}

void BtJoinDiskIo::async_check_files(lt::storage_index_t storage, lt::add_torrent_params const* resume_data,
                                     lt::aux::vector<std::string, lt::file_index_t> links,
                                     std::function<void(lt::status_t, lt::storage_error const&)> handler)
{
    m_inner->async_check_files(storage, resume_data, std::move(links), counted(BtDiskJobs::begin(placeOf(storage), Kind::Check), std::move(handler)));
}

void BtJoinDiskIo::async_stop_torrent(lt::storage_index_t storage, std::function<void()> handler)
{
    const auto place = placeOf(storage);
    auto token = BtDiskJobs::begin(place, place ? place->closeKind() : Kind::Close);
    if (place)
        place->setStopped();   // after the count: no moment without either
    m_inner->async_stop_torrent(storage, counted(std::move(token), std::move(handler)));
}

void BtJoinDiskIo::async_rename_file(lt::storage_index_t storage, lt::file_index_t index, std::string name,
                                     std::function<void(std::string const&, lt::file_index_t, lt::storage_error const&)> handler)
{
    m_inner->async_rename_file(storage, index, std::move(name), counted(BtDiskJobs::begin(placeOf(storage), Kind::Move), std::move(handler)));
}

void BtJoinDiskIo::async_delete_files(lt::storage_index_t storage, lt::remove_flags_t options, std::function<void(lt::storage_error const&)> handler)
{
    m_inner->async_delete_files(storage, options, counted(BtDiskJobs::begin(placeOf(storage), Kind::Delete), std::move(handler)));
}

void BtJoinDiskIo::async_set_file_priority(
    lt::storage_index_t storage, lt::aux::vector<lt::download_priority_t, lt::file_index_t> prio,
    std::function<void(lt::storage_error const&, lt::aux::vector<lt::download_priority_t, lt::file_index_t>)> handler)
{
    const auto place = placeOf(storage);
    if (place && leavesFilesOut(prio, nullptr))
        place->setPartFile();
    // a file wanted again: its blocks move out of the part file
    m_inner->async_set_file_priority(storage, std::move(prio), counted(BtDiskJobs::begin(place, Kind::Move), std::move(handler)));
}

void BtJoinDiskIo::async_clear_piece(lt::storage_index_t storage, lt::piece_index_t index, std::function<void(lt::piece_index_t)> handler)
{
    m_inner->async_clear_piece(storage, index, std::move(handler));
}

void BtJoinDiskIo::update_stats_counters(lt::counters& c) const
{
    m_inner->update_stats_counters(c);
}

std::vector<lt::open_file_state> BtJoinDiskIo::get_status(lt::storage_index_t storage) const
{
    return m_inner->get_status(storage);
}

void BtJoinDiskIo::abort(bool wait)
{
    m_ready->close();   // on the network thread, the session still whole
    m_inner->abort(wait);
}

void BtJoinDiskIo::submit_jobs()
{
    m_inner->submit_jobs();
}

void BtJoinDiskIo::settings_updated()
{
    m_inner->settings_updated();
}

void BtJoinDiskIo::readForHook(lt::storage_index_t storage, int pieceSize, std::shared_ptr<BtJoinHook> hook,
                               std::shared_ptr<Pending> state, lt::disk_job_flags_t)
{
    struct Read {
        std::vector<char> data;
        int left = 0;
        bool failed = false;
    };
    auto read = std::make_shared<Read>();
    read->data.resize(std::size_t(pieceSize));
    read->left = (pieceSize + kReadBlock - 1) / kReadBlock;
    const auto ask = [ready = m_ready, hook, state, read] {
        if (read->failed) {
            // no bytes, no judge: libtorrent's own verdict stands
            state->finish(false);
            return;
        }
        std::optional<std::uint64_t> id;
        {
            std::scoped_lock lock(ready->mutex);
            if (ready->alive) {
                id = ready->nextId++;
                ready->pending.emplace(*id, state);
            }
        }
        if (!id) {   // the session ends: no verdict would come back
            state->finish(false);
            return;
        }
        const auto verdict = std::make_shared<Verdict>(ready, *id);
        hook->pieceHashed(state->piece, std::move(read->data), [verdict](bool spoil) { verdict->give(spoil); });
        verdict->setLate();
    };
    const auto token = BtDiskJobs::begin(placeOf(storage), Kind::Read);   // the piece: one read
    for (int offset = 0; offset < pieceSize; offset += kReadBlock) {
        lt::peer_request r;
        r.piece = state->piece;
        r.start = offset;
        r.length = std::min(kReadBlock, pieceSize - offset);
        const auto len = std::size_t(r.length);
        m_inner->async_read(storage, r,
                            [read, offset, len, ask, token](lt::disk_buffer_holder buf, lt::storage_error const& err) {
                                // the holder has no size: the request's length is what was read
                                if (err || !buf.data())
                                    read->failed = true;
                                else
                                    std::memcpy(read->data.data() + offset, buf.data(), len);
                                // handlers run on libtorrent's network thread, one at a time
                                if (--read->left == 0)
                                    ask();
                            },
                            {});
    }
    m_inner->submit_jobs();
}

BtDiskJobs::PlacePtr BtJoinDiskIo::placeOf(lt::storage_index_t storage) const
{
    std::scoped_lock lock(m_mutex);
    auto it = m_places.find(storage);
    return it == m_places.end() ? nullptr : it->second;
}

std::shared_ptr<BtJoinHook> BtJoinDiskIo::hookOf(lt::storage_index_t storage) const
{
    std::scoped_lock lock(m_mutex);
    auto hash = m_hashOf.find(storage);
    if (hash == m_hashOf.end())
        return nullptr;
    auto it = m_hooks.find(hash->second);
    return it == m_hooks.end() ? nullptr : it->second;
}

} // namespace eMule::bt
