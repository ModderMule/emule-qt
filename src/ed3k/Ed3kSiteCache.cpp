/// @file Ed3kSiteCache.cpp
/// @brief Website manifests and members on disk (name.md §6.4) — implementation.

#include "Ed3kSiteCache.h"

#include "Ed3kStore.h"

#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QThreadPool>

#include <algorithm>
#include <span>
#include <utility>
#include <vector>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

/// a file of this cache (others in the folder are left alone)
bool ours(const QString& name)
{
    return name.startsWith(QLatin1String("m-")) || name.startsWith(QLatin1String("s-"));
}

std::span<const std::byte> spanOf(const QByteArray& b)
{
    return std::as_bytes(std::span{b.constData(), std::size_t(b.size())});
}

bool underRoot(const QByteArray& data, const ffi::Root& root)
{
    ffi::Hasher h;
    const bool fed = bool(h.update(spanOf(data)));
    const auto done = h.finish();
    return fed && done && done->root == root && done->size == std::uint64_t(data.size());
}

/// the file time is the LRU order after a restart: not every use needs it
constexpr qint64 kTouchMs = 60'000;

} // namespace

Ed3kSiteCache::Ed3kSiteCache(QString dir, std::uint64_t max)
    : m_dir(std::move(dir))
    , m_max(max)
{
    scan();
}

void Ed3kSiteCache::setMax(std::uint64_t max)
{
    m_max = max;
    evict();
}

void Ed3kSiteCache::putManifest(const QString& site, const QByteArray& manifest)
{
    if (site.isEmpty() || manifest.isEmpty())
        return;
    put(manifestName(site), manifest);
}

std::optional<QByteArray> Ed3kSiteCache::manifest(const QString& site)
{
    return site.isEmpty() ? std::nullopt : read(manifestName(site));
}

void Ed3kSiteCache::putMember(const ffi::Root& root, const QByteArray& data)
{
    const QString name = memberName(root);
    if (const auto it = m_kept.find(name); it != m_kept.end()) {
        use(name, it->second);
        return;
    }
    put(name, data);
}

std::optional<QByteArray> Ed3kSiteCache::member(const ffi::Root& root)
{
    auto data = read(memberName(root));
    if (!data)
        return std::nullopt;
    // only verified bytes are sent (§6.3): a file that is not under its root is dropped
    if (!underRoot(*data, root)) {
        dropMember(root);
        return std::nullopt;
    }
    return data;
}

bool Ed3kSiteCache::hasMember(const ffi::Root& root) const
{
    return m_kept.contains(memberName(root));
}

std::uint64_t Ed3kSiteCache::memberSize(const ffi::Root& root) const
{
    const auto it = m_kept.find(memberName(root));
    return it == m_kept.end() ? 0 : it->second.size;
}

QString Ed3kSiteCache::memberPath(const ffi::Root& root)
{
    const QString name = memberName(root);
    const auto it = m_kept.find(name);
    if (it == m_kept.end() || BackgroundFileWriter::instance().pending(path(name)))
        return {};
    use(name, it->second);
    return path(name);
}

std::optional<QByteArray> Ed3kSiteCache::readVerified(const QString& path, const ffi::Root& root)
{
    QByteArray data = readBlob(path);
    if (data.isEmpty() || !underRoot(data, root))
        return std::nullopt;
    return data;
}

void Ed3kSiteCache::dropMember(const ffi::Root& root)
{
    logEd3kWarning(QStringLiteral("ed3k: a kept website member is not under its root, removed"));
    remove(memberName(root));
}

bool Ed3kSiteCache::hasManifest(const QString& site) const
{
    return !site.isEmpty() && m_kept.contains(manifestName(site));
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kSiteCache::scan()
{
    m_bytes = 0;
    m_kept.clear();
    const QDir d(m_dir);
    for (const QFileInfo& fi : d.entryInfoList(QDir::Files | QDir::NoDotAndDotDot)) {
        if (!ours(fi.fileName()))
            continue;
        const auto size = std::uint64_t(std::max<qint64>(0, fi.size()));
        const qint64 at = fi.lastModified().toMSecsSinceEpoch();
        m_kept[fi.fileName()] = Kept{size, at, at};
        m_bytes += size;
    }
    evict();
}

void Ed3kSiteCache::use(const QString& name, Kept& kept)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    kept.usedMs = now;
    if (now - kept.touchedMs < kTouchMs)
        return;
    kept.touchedMs = now;
    QThreadPool::globalInstance()->start([p = path(name)] {
        QFile f(p);
        // never made anew: it may be evicted meanwhile
        if (f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly))
            f.setFileTime(QDateTime::currentDateTimeUtc(), QFileDevice::FileModificationTime);
    });
}

void Ed3kSiteCache::put(const QString& name, const QByteArray& data)
{
    // one larger than all is not kept at all
    if (std::uint64_t(data.size()) > m_max)
        return;
    // was: writeBlob here (an fsync on the main thread)
    BackgroundFileWriter::instance().write(path(name), data, &BackgroundFileWriter::saveFile);
    Kept& kept = m_kept[name];
    m_bytes -= std::min(m_bytes, kept.size);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    kept = Kept{std::uint64_t(data.size()), now, now};
    m_bytes += kept.size;
    evict(name);
}

std::optional<QByteArray> Ed3kSiteCache::read(const QString& name)
{
    const auto it = m_kept.find(name);
    if (it == m_kept.end())
        return std::nullopt;
    const auto queued = BackgroundFileWriter::instance().pending(path(name));
    QByteArray data = queued ? *queued : readBlob(path(name));
    if (data.isEmpty()) {
        remove(name);   // gone from the folder, or never written
        return std::nullopt;
    }
    use(name, it->second);
    return data;
}

void Ed3kSiteCache::remove(const QString& name)
{
    const auto it = m_kept.find(name);
    if (it == m_kept.end())
        return;
    // was: discard() + QFile::remove, a wait for the disk on the main thread
    BackgroundFileWriter::instance().removeLater(path(name));
    m_bytes -= std::min(m_bytes, it->second.size);
    m_kept.erase(it);
}

void Ed3kSiteCache::evict(const QString& keep)
{
    if (m_bytes <= m_max)
        return;
    // §6.4 (batch 13 #13): a set the user chose to follow goes only when the user removes it
    const Keep spare = m_keep ? m_keep() : Keep{};
    QSet<QString> spared;
    for (const QString& site : spare.sites)
        spared.insert(manifestName(site));
    for (const ffi::Root& root : spare.members)
        spared.insert(memberName(root));
    // the sites viewed longest ago first
    std::vector<std::pair<qint64, QString>> order;
    for (const auto& [name, kept] : m_kept)
        if (name != keep && !spared.contains(name))
            order.emplace_back(kept.usedMs, name);
    std::ranges::sort(order);
    for (const auto& [used, name] : order) {
        if (m_bytes <= m_max)
            break;
        remove(name);
    }
}

QString Ed3kSiteCache::path(const QString& name) const
{
    return QDir(m_dir).filePath(name);
}

QString Ed3kSiteCache::memberName(const ffi::Root& root)
{
    return QStringLiteral("m-")
           + QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(root.bytes.data()), qsizetype(root.bytes.size())).toHex());
}

QString Ed3kSiteCache::manifestName(const QString& site)
{
    return QStringLiteral("s-") + site;
}

} // namespace eMule::ed3k
