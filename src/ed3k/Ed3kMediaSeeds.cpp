/// @file Ed3kMediaSeeds.cpp
/// @brief Set versions a site node seeds — implementation.

#include "Ed3kMediaSeeds.h"

#include "Ed3kMediaFiles.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSetManifest.h"

#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUrl>

#include <algorithm>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

constexpr std::uint64_t kBlockSize = 256 * 1024;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString b32(std::span<const std::uint8_t> bytes)
{
    return base32(bytes).toLower();
}

std::optional<ffi::Root> rootOf(const QString& text)
{
    const auto raw = fromBase32(text);
    if (!raw || raw->size() != 32)
        return std::nullopt;
    ffi::Root r;
    std::copy_n(reinterpret_cast<const std::uint8_t*>(raw->constData()), 32, r.bytes.begin());
    return r;
}

} // namespace

Ed3kMediaSeeds::Ed3kMediaSeeds(Ed3kNames& names, const QString& file, QObject* parent)
    : QObject(parent)
    , m_names(names)
    , m_file(file)
{
    load();
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kMediaSeeds::pump);
    connect(&m_names, &Ed3kNames::pinnedReady, this, [this] { pump(); }, Qt::QueuedConnection);
    auto& files = m_names.mediaFiles();
    connect(&files, &Ed3kMediaFiles::fileReady, this, [this](const QByteArray& root) { onFileDone(root, true); }, Qt::QueuedConnection);
    connect(&files, &Ed3kMediaFiles::fileFailed, this, [this](const QByteArray& root) { onFileDone(root, false); }, Qt::QueuedConnection);
}

void Ed3kMediaSeeds::setBaseUrl(const QString& url)
{
    QString base = url.trimmed();
    while (base.endsWith(QLatin1Char('/')))
        base.chop(1);
    const QUrl u(base, QUrl::StrictMode);
    if (!base.isEmpty() && (!u.isValid() || u.host().isEmpty() || (u.scheme() != QLatin1String("http") && u.scheme() != QLatin1String("https")))) {
        logEd3kWarning(QStringLiteral("ed3k: media seedUrl is no http(s) URL: seeds are fetched over ed3k only"));
        base.clear();
    }
    if (base == m_base)
        return;
    m_base = base;
    m_files.clear();   // their URLs
    pump();
}

void Ed3kMediaSeeds::add(const ffi::Key32& key, const QByteArray& id, const ffi::Root& b3, std::uint64_t sz)
{
    const Seed s{key, id, sz};
    if (const auto it = m_seeds.find(b3); it != m_seeds.end() && it->second.key == key && it->second.id == id && it->second.sz == sz) {
        pump();   // idempotent: looked at again
        return;
    }
    m_seeds[b3] = s;
    m_files.erase(b3);
    save();
    logEd3k(QStringLiteral("ed3k: media server seeds set version %1").arg(b32(b3.bytes)));
    pump();
}

void Ed3kMediaSeeds::addFile(const ffi::Root& root, std::uint64_t sz)
{
    if (const auto it = m_seeds.find(root); it != m_seeds.end() && it->second.single() && it->second.sz == sz) {
        pump();
        return;
    }
    m_seeds[root] = Seed{{}, {}, sz};
    m_files.erase(root);
    save();
    logEd3k(QStringLiteral("ed3k: media server seeds file %1").arg(b32(root.bytes)));
    pump();
}

bool Ed3kMediaSeeds::remove(const ffi::Root& b3)
{
    if (!m_seeds.erase(b3))
        return false;
    m_files.erase(b3);
    save();
    logEd3k(QStringLiteral("ed3k: media server stops seeding set version %1").arg(b32(b3.bytes)));
    pump();   // pins of its files dropped
    return true;
}

std::set<ffi::Root> Ed3kMediaSeeds::manifests() const
{
    std::set<ffi::Root> out;
    for (const auto& [b3, s] : m_seeds)
        if (!s.single())
            out.insert(b3);
    return out;
}

bool Ed3kMediaSeeds::complete(const ffi::Root& b3)
{
    const auto it = m_seeds.find(b3);
    if (it == m_seeds.end())
        return false;
    const auto& files = knownFilesOf(b3, it->second);
    if (!it->second.single() && !m_files.contains(b3))
        return false;   // the manifest alone: its members not known yet
    auto& media = m_names.mediaFiles();
    return std::ranges::all_of(files, [&](const File& f) { return !media.held(f.root, f.size).isEmpty(); });
}

void Ed3kMediaSeeds::setTimes(int tickMs, int retryMs)
{
    m_tick.setInterval(std::max(tickMs, 10));
    m_retryMs = std::max(retryMs, 0);
}

void Ed3kMediaSeeds::setActive(bool on)
{
    if (on == m_active)
        return;
    m_active = on;
    if (on) {
        m_tick.start();
        pump();
    } else {
        m_tick.stop();
    }
}

void Ed3kMediaSeeds::pump()
{
    if (!m_active)
        return;
    auto& media = m_names.mediaFiles();
    std::set<ffi::Root> pinned;
    std::vector<File> todo;
    for (const auto& [b3, s] : m_seeds) {
        const auto& files = knownFilesOf(b3, s);
        // no manifest yet (none on disk, none from peers): followed pinned (key, id, size checked)
        if (!s.single() && !m_names.hasPinnedManifest(b3) && !m_names.pinnedPending(b3))
            (void)m_names.followPinned(s.key, s.id, b3, s.sz);
        for (const File& f : files) {
            pinned.insert(f.root);
            if (!media.held(f.root, f.size).isEmpty())
                media.setOffer(f.root, f.url, f.hashes);
            else
                todo.push_back(f);
        }
    }
    media.setPinned(std::move(pinned));
    if (m_current && media.isFetching(*m_current))
        return;
    m_current.reset();
    const qint64 now = nowMs();
    for (const File& f : todo) {
        if (const auto failed = m_failed.find(f.root); failed != m_failed.end() && now - failed->second < m_retryMs)
            continue;
        switch (media.fetch(f.root, f.size, f.url.isEmpty() ? QUrl() : QUrl(f.url), true)) {
        case Ed3kMediaFiles::Fetch::Started:
        case Ed3kMediaFiles::Fetch::Fetching:
            m_current = f.root;
            return;
        case Ed3kMediaFiles::Fetch::Held:
            continue;
        case Ed3kMediaFiles::Fetch::Failed:
            if (!media.canFetch())
                return;   // not running: the next tick
            [[fallthrough]];   // this file only (size, refused download): the others go on
        default:
            // given up, too large or busy: the others first
            m_failed[f.root] = now;
            logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: seed file %1 not fetched now").arg(b32(f.root.bytes)); });
            continue;
        }
    }
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kMediaSeeds::load()
{
    const QByteArray kept = BackgroundFileWriter::readFile(m_file).value_or(QByteArray());
    for (const QByteArray& line : kept.split('\n')) {
        const QStringList cols = QString::fromLatin1(line).trimmed().split(QLatin1Char('\t'));
        if (cols.size() != 4)
            continue;
        const auto b3 = rootOf(cols[0]);
        if (cols[1] == QLatin1String("-") && cols[2] == QLatin1String("-")) {
            bool ok = false;
            const std::uint64_t sz = cols[3].toULongLong(&ok);
            if (b3 && ok && sz > 0)
                m_seeds[*b3] = Seed{{}, {}, sz};
            continue;
        }
        const auto keyRaw = fromBase32(cols[1]);
        const auto key = keyRaw ? Ed3kNames::keyFrom(*keyRaw) : std::nullopt;
        const auto id = fromBase32(cols[2]);
        bool ok = false;
        const std::uint64_t sz = cols[3].toULongLong(&ok);
        if (b3 && key && id && !id->isEmpty() && ok && sz > 0)
            m_seeds[*b3] = Seed{*key, *id, sz};
    }
}

void Ed3kMediaSeeds::save() const
{
    QByteArray out;
    for (const auto& [b3, s] : m_seeds) {
        if (s.single()) {
            out += (b32(b3.bytes) + QStringLiteral("\t-\t-\t") + QString::number(s.sz) + QLatin1Char('\n')).toLatin1();
            continue;
        }
        const QByteArray id = s.id;
        out += (b32(b3.bytes) + QLatin1Char('\t') + b32(s.key) + QLatin1Char('\t')
                 + b32(std::span(reinterpret_cast<const std::uint8_t*>(id.constData()), std::size_t(id.size()))) + QLatin1Char('\t')
                 + QString::number(s.sz) + QLatin1Char('\n'))
                    .toLatin1();
    }
    // was: QSaveFile here, its fsync on the main thread per request
    BackgroundFileWriter::instance().write(m_file, out, &BackgroundFileWriter::saveFile);
}

const std::vector<Ed3kMediaSeeds::File>& Ed3kMediaSeeds::knownFilesOf(const ffi::Root& b3, const Seed& s)
{
    // was: the manifest read and parsed for every seed at every tick
    if (const auto it = m_files.find(b3); it != m_files.end())
        return it->second;
    auto files = filesOf(b3, s);
    if (s.single() || m_names.hasPinnedManifest(b3))
        return m_files[b3] = std::move(files);
    // the manifest alone, not kept: asked again
    m_unknown = std::move(files);
    return m_unknown;
}

std::vector<Ed3kMediaSeeds::File> Ed3kMediaSeeds::filesOf(const ffi::Root& b3, const Seed& s)
{
    std::vector<File> out;
    if (s.single()) {
        // the daemon serves it by root; no hash body there: hashed whole once read
        out.push_back(File{b3, s.sz, m_base.isEmpty() ? QString() : m_base + QStringLiteral("/ed3k/v1/file/") + b32(b3.bytes), QString()});
        return out;
    }
    const QString base = m_base.isEmpty() ? QString() : m_base + QStringLiteral("/ed3k/v1/set/") + b32(b3.bytes);
    // the manifest itself: peers following the set fetch it by b3
    out.push_back(File{b3, s.sz, base.isEmpty() ? QString() : base + QStringLiteral("/ed3k/set"), QString()});
    QByteArray manifest = m_names.pinnedManifest(b3);
    auto& media = m_names.mediaFiles();
    if (manifest.isEmpty()) {
        // fetched as a file (from the daemon, say): taken once it names this set
        if (const QString path = media.held(b3, s.sz); !path.isEmpty()) {
            QFile f(path);
            if (f.open(QIODevice::ReadOnly))
                manifest = f.readAll();
            const auto m = Ed3kSetManifest::parse(manifest);
            if (m && m->key == Ed3kNames::toBytes(s.key) && m->id == s.id) {
                m_names.setPinnedManifest(b3, manifest);
            } else {
                logEd3kWarning(QStringLiteral("ed3k: seed %1: the manifest is not of the set named").arg(b32(b3.bytes)));
                manifest.clear();
            }
        }
    }
    const auto m = Ed3kSetManifest::parse(manifest);
    if (!m)
        return out;
    std::set<ffi::Root> seen{b3};
    for (const Ed3kSetEntry& e : m->files) {
        if (e.isSet || e.mount || e.isSealed() || e.size == 0)
            continue;
        File f{e.root, e.size, {}, {}};
        if (!base.isEmpty()) {
            f.url = base + QLatin1Char('/') + QString::fromLatin1(QUrl::toPercentEncoding(e.path, "/"));
            if (e.size > kBlockSize)
                f.hashes = base + QStringLiteral("/ed3k/") + b32(e.root.bytes);
        }
        if (seen.insert(f.root).second)
            out.push_back(std::move(f));
    }
    return out;
}

void Ed3kMediaSeeds::onFileDone(const QByteArray& root, bool ok)
{
    if (!m_current || Ed3kNames::toBytes(m_current->bytes) != root)
        return;
    if (!ok)
        m_failed[*m_current] = nowMs();
    else
        m_failed.erase(*m_current);
    m_current.reset();
    pump();
}

} // namespace eMule::ed3k
