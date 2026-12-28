#include "SharedFileOrigins.h"

#include "utils/BackgroundFileWriter.h"

#include <algorithm>
#include <utility>

namespace eMule {

void SharedFileOrigins::load()
{
    m_origins.clear();
    m_order.clear();
    m_dirty = false;
    if (m_listPath.isEmpty())
        return;
    const auto raw = BackgroundFileWriter::readFile(m_listPath);   // a queued save is newer
    if (!raw)
        return;
    for (const QByteArray& line : raw->split('\n')) {
        const QList<QByteArray> parts = line.trimmed().split(' ');
        if (parts.size() == 2 && parts.at(0).size() == 32)
            add(QByteArray::fromHex(parts.at(0)), Origins(parts.at(1).toInt()));
    }
}

bool SharedFileOrigins::note(const QByteArray& hash, Origins origins)
{
    if (!add(hash, origins))
        return false;
    m_dirty = true;
    return true;
}

void SharedFileOrigins::save()
{
    if (!std::exchange(m_dirty, false) || m_listPath.isEmpty())
        return;
    QByteArray out;
    out.reserve(m_order.size() * 35);
    for (const MD4Key& h : std::as_const(m_order))
        out += QByteArrayView(reinterpret_cast<const char*>(h.data.data()), 16).toByteArray().toHex() + ' ' + QByteArray::number(m_origins.value(h).toInt()) + '\n';
    BackgroundFileWriter::instance().write(m_listPath, std::move(out), {});
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

bool SharedFileOrigins::add(const QByteArray& hash, Origins origins)
{
    origins &= Origins(Torrent | Usenet | Hoster);
    // all zero: no eD2K hash yet
    if (!origins || hash.size() != 16 || std::ranges::all_of(hash, [](char c) { return c == 0; }))
        return false;
    const MD4Key key = keyOf(hash);
    const auto it = m_origins.find(key);
    if (it != m_origins.end()) {
        if ((*it & origins) == origins)
            return false;
        *it |= origins;
        return true;
    }
    m_origins.insert(key, origins);
    m_order.append(key);
    while (m_order.size() > kMaxEntries)
        m_origins.remove(m_order.takeFirst());
    return true;
}

} // namespace eMule
