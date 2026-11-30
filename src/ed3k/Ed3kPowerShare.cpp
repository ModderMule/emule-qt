/// @file Ed3kPowerShare.cpp
/// @brief PowerShare's ed3k side — implementation.

#include "Ed3kPowerShare.h"

#include "Ed3kSession.h"
#include "Ed3kShared.h"
#include "Ed3kUploads.h"

#include "app/AppContext.h"

#include <QPointer>

#include <algorithm>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

/// Roots of no shared file (sets, torrents) are looked for again after this
constexpr qint64 kRescanMs = 60'000;

} // namespace

Ed3kPowerShare::Ed3kPowerShare(Ed3kSession& session, const Ed3kShared& shared, const Ed3kUploads& uploads, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_shared(shared)
    , m_uploads(uploads)
{
    connect(&m_session, &Ed3kSession::eventPolled, this,
            [this](const ffi::Event& ev, bool*) { onEventPolled(ev, ffi::KeyKind::Node); }, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::keyedEventPolled, this,
            [this](const ffi::Event& ev, ffi::KeyKind key, bool*) {
                if (key == ffi::KeyKind::Anon)
                    onEventPolled(ev, key);
            },
            Qt::DirectConnection);
    // the engine's lookups went with it
    connect(&m_session, &Ed3kSession::statusChanged, this, [this] {
        if (m_session.isRunning())
            return;
        for (auto& [lookup, done] : std::exchange(m_lookups, {}))
            done(std::nullopt);
    });
    connect(&m_uploads, &Ed3kUploads::turnEnded, this, [this](const ffi::Root& root, std::uint64_t bytes) {
        resolve({root});
        if (const QByteArray* hash = hashOf(root); hash && bytes > 0)
            emit uploaded(*hash, bytes);
    });
}

PowerShareEd3k Ed3kPowerShare::side()
{
    QPointer self(this);
    PowerShareEd3k s;
    s.requesters = [self] { return self ? self->requesters() : std::vector<PowerShareEd3k::Requester>{}; };
    s.ready = [self](const QByteArray& hash) { return self && self->ready(hash); };
    s.hashOfRoot = [self](const QByteArray& root) { return self ? self->hashOfRoot(root) : QByteArray(); };
    s.ask = [self](const QByteArray& hash, uint64, Done done) -> std::function<void()> {
        return self ? self->ask(hash, std::move(done)) : nullptr;
    };
    return s;
}

std::vector<PowerShareEd3k::Requester> Ed3kPowerShare::requesters()
{
    std::vector<Ed3kUploads::Row> rows = m_uploads.waiting();
    std::ranges::move(m_uploads.uploading(), std::back_inserter(rows));
    std::set<ffi::Root> roots;
    for (const auto& r : rows)
        roots.insert(r.root);
    resolve(roots);

    std::vector<PowerShareEd3k::Requester> out;
    for (const auto& r : rows)
        if (const QByteArray* hash = hashOf(r.root))
            out.push_back({*hash, !r.holding, r.haveKnown && std::ranges::any_of(r.have, [](char c) { return c != 0; })});
    return out;
}

bool Ed3kPowerShare::ready(const QByteArray& hash) const
{
    return m_session.isRunning() && theApp.ed3kConnected && theApp.ed3kConnected() && m_shared.rootOf(hash);
}

QByteArray Ed3kPowerShare::hashOfRoot(const QByteArray& root) const
{
    ffi::Root r;
    if (std::size_t(root.size()) != r.bytes.size())
        return {};
    std::ranges::copy(root, r.bytes.begin());
    const QByteArray* hash = hashOf(r);
    return hash ? *hash : QByteArray();
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

std::function<void()> Ed3kPowerShare::ask(const QByteArray& hash, Done done)
{
    auto* e = m_session.engine();
    const auto root = m_shared.rootOf(hash);
    if (!e || !root)
        return nullptr;
    // hops.md §1: under the key the file is held under
    const ffi::KeyKind key = m_shared.keyOfRoot(*root).value_or(ffi::KeyKind::Node);
    const auto lookup = key == ffi::KeyKind::Anon ? e->anonSearchSources(m_session.now(), *root)
                                                  : e->searchSources(m_session.now(), *root);
    if (!lookup)
        return nullptr;
    const Lookup id{key, *lookup};
    m_lookups[id] = std::move(done);
    QPointer self(this);
    QMetaObject::invokeMethod(this, [self] {
        if (self && self->m_session.isRunning())
            self->m_session.pump();
    }, Qt::QueuedConnection);
    return [self, id] {
        if (self)
            self->m_lookups.erase(id);
    };
}

void Ed3kPowerShare::onEventPolled(const ffi::Event& event, ffi::KeyKind key)
{
    const auto* found = std::get_if<ffi::event::KadFound>(&event);
    if (!found)
        return;
    const auto it = m_lookups.find({key, found->lookup});
    if (it == m_lookups.end())
        return;
    const Done done = std::move(it->second);
    m_lookups.erase(it);

    std::set<ffi::NodeId> ids(found->anon.begin(), found->anon.end());
    for (const auto& s : found->sources)
        if (!s.hint)
            ids.insert(s.id);
    // nobody, not even us: the lookup did not reach those who hold the records
    if (found->nodes == 0 || ids.empty()) {
        done(std::nullopt);
        return;
    }
    if (const auto own = m_session.nodeId())
        ids.erase(*own);
    if (auto* e = m_session.engine())
        if (const auto anon = e->anonId(); anon && *anon)
            ids.erase(**anon);
    done(AvailabilityLookup::Ed3kCount{static_cast<uint32>(ids.size())});
}

void Ed3kPowerShare::resolve(const std::set<ffi::Root>& roots)
{
    bool scan = false;
    for (const auto& root : roots) {
        const auto it = m_hashes.find(root);
        if (it == m_hashes.end()) {
            scan = true;
        } else if (it->second.isEmpty()) {
            scan = scan || !m_scanned.isValid() || m_scanned.hasExpired(kRescanMs);
        } else if (m_shared.rootOf(it->second) != std::optional(root)) {
            scan = true;   // gone from the share list, or hashed anew
        }
    }
    if (!scan)
        return;
    // one pass for all: the share list may hold tens of thousands of files
    m_scanned.start();
    m_hashes.clear();
    for (const auto& root : roots)
        m_hashes[root];
    m_shared.forEachSharedRoot([this](const QByteArray& hash, const ffi::Root& root) {
        if (const auto it = m_hashes.find(root); it != m_hashes.end())
            it->second = hash;
    });
}

const QByteArray* Ed3kPowerShare::hashOf(const ffi::Root& root) const
{
    const auto it = m_hashes.find(root);
    return it == m_hashes.end() || it->second.isEmpty() ? nullptr : &it->second;
}

} // namespace eMule::ed3k
