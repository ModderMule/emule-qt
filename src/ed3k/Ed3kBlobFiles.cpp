/// @file Ed3kBlobFiles.cpp
/// @brief Small ed3k files kept in memory — implementation.

#include "Ed3kBlobFiles.h"

#include "Ed3kSession.h"

#include <QTimer>

#include <algorithm>

namespace eMule::ed3k {

Ed3kBlobFiles::Ed3kBlobFiles(Ed3kSession& session, const QString& configDir, const QString& tag, const QString& owner, QObject* parent)
    : Ed3kJoinBase(session, configDir, tag, parent)
    , m_owner(owner)
{
}

Ed3kBlobFiles::~Ed3kBlobFiles()
{
    // the waiting callbacks never run (their owners may be gone)
    m_pending.clear();
    if (m_started)
        closeAll();
}

void Ed3kBlobFiles::start()
{
    if (m_started)
        return;
    beginStart();
    // the engine is new: what was published goes out again (the anonymous key's while hiding)
    for (const auto& [root, p] : m_published)
        if (p.key == ffi::KeyKind::Node || m_session.hide().hiding())
            (void)shareOne(p);
}

void Ed3kBlobFiles::stop()
{
    if (!m_started)
        return;
    closeAll();
    // fetches end with the engine
    auto pending = std::move(m_pending);
    m_pending.clear();
    for (auto& [root, p] : pending)
        for (auto& done : p.waiting)
            done(std::nullopt);
}

std::optional<ffi::Root> Ed3kBlobFiles::publish(const QByteArray& file, const QString& name, ffi::KeyKind key)
{
    const Published p{file, name, key};
    // hops.md §1: its key recorded before it is opened (keyOf follows it)
    ffi::Hasher h;
    if (file.isEmpty() || !h.update(spanOf(file)))
        return std::nullopt;
    const auto hashed = h.finish();
    if (!hashed)
        return std::nullopt;
    m_session.hide().record(hashed->root, key);
    m_published[hashed->root] = p;
    keep(hashed->root, file);
    // the anonymous key's while hiding is off: shared when it runs (onHideChanged)
    if (key == ffi::KeyKind::Anon && !m_session.hide().hiding())
        return hashed->root;
    // was: const auto root = shareOne(p); if (!root) return std::nullopt;
    if (!shareOne(p)) {
        m_published.erase(hashed->root);
        return std::nullopt;
    }
    return hashed->root;
}

void Ed3kBlobFiles::withdraw(const ffi::Root& root)
{
    if (m_published.erase(root) == 0)
        return;
    // its records withdrawn, not served from here any more
    // was: if (auto* e = m_session.engine()) (void)e->unpublish(m_session.now(), root);
    if (isShared(root))
        unpublishShared(root, ffi::Publish::Both);   // under its key
    unshare(root);
    pumpSession();
}

void Ed3kBlobFiles::fetch(const ffi::Root& root, std::uint64_t size, Fetched done, int timeoutMs)
{
    if (auto file = cached(root)) {
        done(std::move(file));
        return;
    }
    if (size == 0 || size > sizeMax() || !m_session.engine()) {
        done(std::nullopt);
        return;
    }
    auto& p = m_pending[root];
    p.waiting.push_back(std::move(done));
    if (p.timeout)
        return;   // fetched already
    p.timeout = std::make_unique<QTimer>();
    p.timeout->setSingleShot(true);
    connect(p.timeout.get(), &QTimer::timeout, this, [this, root] {
        stopDownload(root);
        deliver(root, std::nullopt);
    });
    p.timeout->start(std::max(1, timeoutMs));
    if (!fetchBlob(root, size, m_owner, m_nextMember++) && !downloading(root)) {
        // refused: answered from the event loop, never inside the caller
        QTimer::singleShot(0, this, [this, root] { deliver(root, std::nullopt); });
        return;
    }
    pumpSession();
}

std::optional<QByteArray> Ed3kBlobFiles::cached(const ffi::Root& root) const
{
    for (const auto& [r, file] : m_cache)
        if (r == root)
            return file;
    return std::nullopt;
}

std::uint32_t Ed3kBlobFiles::bitrateOf(const QByteArray& file) const
{
    Q_UNUSED(file)
    return 0;
}

std::vector<std::uint64_t> Ed3kBlobFiles::wantedBlocks(const Download& d) const
{
    Q_UNUSED(d)
    return {};
}

void Ed3kBlobFiles::onFileBlock(const Download& d, const ffi::event::Block& b)
{
    Q_UNUSED(d) Q_UNUSED(b)
}

void Ed3kBlobFiles::onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data)
{
    Q_UNUSED(member)
    if (owner != m_owner)
        return;
    // verified block by block against the root: the magic says what it is
    if (!isKind(data)) {
        logDebug([&]() -> QString { return QStringLiteral("%1 is not the file it was found as").arg(hexOf(root.bytes)); });
        deliver(root, QByteArray());   // fetched, another kind: empty
        return;
    }
    keep(root, data);
    deliver(root, data);
}

std::optional<Ed3kJoinBase::FileRead> Ed3kBlobFiles::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    Q_UNUSED(s) Q_UNUSED(offset) Q_UNUSED(len)
    return std::nullopt;   // blobs in memory
}

bool Ed3kBlobFiles::hasOwner(const QString& owner) const
{
    Q_UNUSED(owner)
    return false;
}

void Ed3kBlobFiles::saveOwner(const QString& owner)
{
    Q_UNUSED(owner)
}

void Ed3kBlobFiles::onHideChanged(bool hiding)
{
    // stopped: the base forgot the anonymous shares; they wait for hiding (never node key)
    if (!hiding)
        return;
    for (const auto& [root, p] : m_published)
        if (p.key == ffi::KeyKind::Anon && !isShared(root))
            (void)shareOne(p);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kBlobFiles::deliver(const ffi::Root& root, std::optional<QByteArray> file)
{
    const auto it = m_pending.find(root);
    if (it == m_pending.end())
        return;
    auto waiting = std::move(it->second.waiting);
    m_pending.erase(it);
    for (auto& done : waiting)
        done(file);
}

void Ed3kBlobFiles::keep(const ffi::Root& root, const QByteArray& file)
{
    std::erase_if(m_cache, [&](const auto& kv) { return kv.first == root; });
    m_cache.emplace_back(root, file);
    while (m_cache.size() > kCacheMax)
        m_cache.pop_front();
}

std::optional<ffi::Root> Ed3kBlobFiles::shareOne(const Published& p)
{
    if (!m_started)
        return std::nullopt;
    // was: const auto root = shareBlob(p.file, p.name, std::nullopt);
    const auto root = shareBlob(p.file, p.name, std::nullopt, p.key);   // hops.md §1: the broadcast's key
    if (!root)
        return std::nullopt;
    const QByteArray n = p.name.toUtf8();
    if (shortSlots() && p.key == ffi::KeyKind::Node)
        if (auto* e = m_session.engine())
            (void)e->fileSetShort(*root, true);
    // sources 1: this node, the file held complete (Protocol.md §10.7)
    const ffi::FileInfo fi{*root, std::uint64_t(p.file.size()), std::string(n.constData(), std::size_t(n.size())), std::nullopt, 1, 0, 0,
                           bitrateOf(p.file), 0, 0};
    if (auto ok = publishShared(fi); !ok)
        logWarning(QStringLiteral("\"%1\" not published (error %2)").arg(p.name, errorName(ok.error())));
    pumpSession();
    return root;
}

} // namespace eMule::ed3k
