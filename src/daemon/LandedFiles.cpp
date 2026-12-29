#include "LandedFiles.h"

#include "files/SharedFileList.h"
#include "utils/BackgroundFileWriter.h"


#include <algorithm>

namespace eMule {

namespace {

/// toUtf8 reserves three bytes per character and keeps them
QByteArray heldUtf8(const QString& path)
{
    QByteArray out = path.toUtf8();
    out.squeeze();
    return out;
}

} // namespace

LandedFiles::LandedFiles(QString listPath)
    : m_listPath(std::move(listPath))
{
}

void LandedFiles::load()
{
    m_paths.clear();
    m_keys.clear();
    if (m_listPath.isEmpty())
        return;
    const auto raw = BackgroundFileWriter::readFile(m_listPath);   // a queued save is newer
    if (!raw)
        return;
    for (const QByteArray& line : raw->split('\n')) {
        const QString path = QString::fromUtf8(line).trimmed();
        if (path.isEmpty())
            continue;
        const Key key = keyOf(path);
        if (m_keys.contains(key))
            continue;
        m_keys.insert(key);
        m_paths.append(heldUtf8(path));
    }
}

void LandedFiles::add(const QStringList& paths)
{
    bool added = false;
    for (const QString& path : paths) {
        if (path.isEmpty())
            continue;
        const Key key = keyOf(path);
        if (m_keys.contains(key))
            continue;
        m_keys.insert(key);
        m_paths.append(heldUtf8(path));
        added = true;
    }
    if (!added)
        return;
    while (m_paths.size() > kMaxEntries)
        m_keys.remove(keyOf(QString::fromUtf8(m_paths.takeFirst())));
    save();
}

void LandedFiles::remove(const QStringList& paths)
{
    QSet<Key> gone;
    QSet<QByteArray> exact;
    for (const QString& path : paths) {
        const Key key = keyOf(path);
        if (!m_keys.remove(key))
            continue;
        gone.insert(key);
        exact.insert(path.toUtf8());
    }
    if (gone.isEmpty())
        return;
    dropPaths(gone, exact);
    save();
}

void LandedFiles::rename(const QString& oldPath, const QString& newPath)
{
    if (newPath.isEmpty() || oldPath == newPath || !contains(oldPath))
        return;
    const Key oldKey = keyOf(oldPath);
    const Key newKey = keyOf(newPath);
    m_keys.remove(oldKey);
    const bool listed = m_keys.contains(newKey);
    if (!listed)
        m_keys.insert(newKey);
    auto it = std::ranges::find(m_paths, oldPath.toUtf8());
    if (it == m_paths.end())   // listed in another case or form
        it = std::ranges::find_if(m_paths, [&oldKey](const QByteArray& p) { return keyOf(QString::fromUtf8(p)) == oldKey; });
    if (it != m_paths.end()) {
        if (listed)
            m_paths.erase(it);
        else
            *it = newPath.toUtf8();
    }
    save();
}

bool LandedFiles::contains(const QString& filePath) const
{
    return !m_keys.isEmpty() && !filePath.isEmpty() && m_keys.contains(keyOf(filePath));
}

QStringList LandedFiles::paths() const
{
    QStringList out;
    out.reserve(m_paths.size());
    for (const QByteArray& p : m_paths)
        out.append(QString::fromUtf8(p));
    return out;
}

bool LandedFiles::setBlocking(bool on)
{
    if (on == m_blocking)
        return false;
    m_blocking = on;
    return true;
}

std::size_t LandedFiles::memoryBytes() const
{
    return m_memory.get([this] {
        std::size_t n = HeapEstimate::table(m_keys) + std::size_t(m_paths.capacity()) * sizeof(QByteArray);
        for (const QByteArray& p : m_paths)
            n += HeapEstimate::of(p);
        return n;
    });
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

LandedFiles::Key LandedFiles::keyOf(const QString& path)
{
    return PathId::of(SharedFileList::pathKey(path));
}

void LandedFiles::dropPaths(const QSet<Key>& keys, const QSet<QByteArray>& exact)
{
    if (m_paths.removeIf([&exact](const QByteArray& p) { return exact.contains(p); }) >= keys.size())
        return;
    // the rest: listed in another case or form
    m_paths.removeIf([&keys](const QByteArray& p) { return keys.contains(keyOf(QString::fromUtf8(p))); });
}

void LandedFiles::save() const
{
    if (m_listPath.isEmpty())
        return;
    QByteArray out;
    for (const QByteArray& p : m_paths)
        out += p + '\n';
    BackgroundFileWriter::instance().write(m_listPath, std::move(out), {});   // off the main thread (report 43)
}

} // namespace eMule
