#include "LandedCategories.h"

#include "files/SharedFileList.h"
#include "prefs/DownloadCategory.h"
#include "utils/BackgroundFileWriter.h"

#include <utility>

namespace eMule {

void LandedCategories::load(const QString& listPath)
{
    m_listPath = listPath;
    m_byKey.clear();
    m_order.clear();
    m_dirty = false;
    const auto raw = BackgroundFileWriter::readFile(m_listPath);   // a queued save is newer
    if (!raw)
        return;
    for (const QByteArray& line : raw->split('\n')) {
        const qsizetype space = line.indexOf(' ');
        const int category = space > 0 ? line.left(space).toInt() : 0;
        const QString key = QString::fromUtf8(line.mid(space + 1));
        if (category > 0 && !key.isEmpty())
            add(key, category);
    }
}

void LandedCategories::save()
{
    if (!std::exchange(m_dirty, false) || m_listPath.isEmpty())
        return;
    QByteArray out;
    for (const QString& key : std::as_const(m_order))
        out += QByteArray::number(m_byKey.value(key)) + ' ' + key.toUtf8() + '\n';
    BackgroundFileWriter::instance().write(m_listPath, std::move(out), {});
}

void LandedCategories::note(const QStringList& paths, int category)
{
    if (category <= 0)
        return;
    for (const QString& p : paths) {
        if (p.isEmpty() || p.contains(u'\n'))
            continue;
        add(SharedFileList::pathKey(p), category);
        m_dirty = true;
    }
}

int LandedCategories::take(const QString& path)
{
    if (m_byKey.isEmpty())
        return 0;
    const QString key = SharedFileList::pathKey(path);
    const int category = m_byKey.take(key);
    if (category != 0) {
        m_order.removeOne(key);
        m_dirty = true;
    }
    return category;
}

void LandedCategories::remap(const QHash<uint32, uint32>& oldToNew)
{
    if (m_byKey.isEmpty())
        return;
    m_byKey.removeIf([&](auto it) {
        it.value() = remapCategoryIndex(it.value(), oldToNew);
        return it.value() == 0;
    });
    m_order.removeIf([this](const QString& key) { return !m_byKey.contains(key); });
    m_dirty = true;
    save();
}

LandedCategories& LandedCategories::instance()
{
    static LandedCategories list;
    return list;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void LandedCategories::add(const QString& key, int category)
{
    if (m_byKey.contains(key))
        m_order.removeOne(key);   // noted again: newest now
    m_byKey.insert(key, category);
    m_order.append(key);
    while (m_order.size() > kMaxEntries)
        m_byKey.remove(m_order.takeFirst());
}

} // namespace eMule
