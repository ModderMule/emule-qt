#include "pch.h"
/// @file SharedDirSet.cpp
/// @brief Shared folder list with recursive folders — implementation.

#include "files/SharedDirSet.h"

#include "prefs/Preferences.h"
#include "utils/FolderList.h"
#include "utils/PathUtils.h"
#include "utils/SharedDirState.h"

#include <QCborArray>
#include <QFileInfo>
#include <QHash>

#include <algorithm>

namespace eMule {

using SharedDirState::DirIndex;
using SharedDirState::dirKey;
using SharedDirState::isBelowKey;
using SharedDirState::parentKey;

namespace {

QStringList toStringList(const QCborValue& value)
{
    QStringList out;
    for (const QCborValue& v : value.toArray())
        out.append(v.toString());
    return out;
}

/// @p key is strictly below an entry of @p tops
bool isBelowAny(const QString& key, const DirIndex& tops)
{
    for (QString up = parentKey(key); !up.isEmpty(); up = parentKey(up))
        if (tops.containsKey(up))
            return true;
    return false;
}

/// Recursive entries still shared, and the excluded ones still below one of them
void prune(SharedDirSet& set)
{
    const DirIndex listed(set.dirs);
    DirIndex roots;
    set.recursive.removeIf([&](const QString& d) { return !listed.contains(d) || !roots.add(d); });
    DirIndex seen;
    set.excluded.removeIf([&](const QString& d) {
        return listed.contains(d) || !isBelowAny(dirKey(d), roots) || !seen.add(d);
    });
}

class Walker {
public:
    Walker(const SharedDirSet& set, const SharedDirWalkRules& rules)
        : m_rules(rules)
        , m_shared(set.dirs)
        , m_excluded(set.excluded)
        , m_count(set.dirs.size())
    {
        for (const QString& d : set.recursive)
            if (m_shared.contains(d) && m_roots.add(d))
                m_rootDirs.append(d);
        for (const QString& d : set.dirs)
            m_sharedByParent[parentKey(dirKey(d))].append(d);
        // outer ones first: they cover the ones inside
        std::ranges::stable_sort(m_rootDirs, {}, [](const QString& d) { return dirKey(d).size(); });
    }

    SharedDirWalk run(const QStringList& scope)
    {
        for (const QString& d : std::as_const(m_rootDirs))
            m_rootCanonicals.append(QFileInfo(d).canonicalFilePath());
        if (scope.isEmpty()) {
            for (const QString& d : std::as_const(m_rootDirs))
                visit(d, true);
        } else {
            for (const QString& d : scope)
                if (m_shared.contains(d) && isCovered(dirKey(d)))
                    visit(d, false);
        }
        return std::move(m_out);
    }

private:
    /// At or below a recursive folder, with no refused one between
    bool isCovered(const QString& key) const
    {
        for (QString up = key; !up.isEmpty(); up = parentKey(up)) {
            if (m_roots.containsKey(up))
                return true;
            if (m_rules.refused.contains(up))
                return false;
        }
        return false;
    }

    /// A link into a recursive folder or to one above itself: shared there already, or a loop
    bool isInnerLink(const QString& canonicalParent, const QString& name, const QString& canonical) const
    {
        const QString prefix = canonicalParent.endsWith(u'/') ? canonicalParent : canonicalParent + u'/';
        if (dirKey(canonical) == dirKey(prefix + name))
            return false;
        const QString key = dirKey(canonical);
        if (key == dirKey(canonicalParent) || isBelowKey(dirKey(canonicalParent), key))
            return true;
        return std::ranges::any_of(m_rootCanonicals, [&key](const QString& root) {
            return key == dirKey(root) || isBelowKey(key, dirKey(root));
        });
    }

    void visit(const QString& dir, bool deep)
    {
        const QString canonical = QFileInfo(dir).canonicalFilePath();
        if (canonical.isEmpty() || m_walked.contains(canonical))
            return;   // not there (an unmounted drive keeps its entries), or seen
        m_walked.insert(canonical);

        const bool shared = m_shared.contains(dir);
        QSet<QString> present;
        for (const QString& path : visibleSubfolders(dir)) {
            const QString key = dirKey(path);
            present.insert(key);
            const QString name = path.mid(path.lastIndexOf(u'/') + 1);
            if (m_rules.refused.contains(key) || Preferences::isSkippedFolder(name, m_rules.skipped))
                continue;
            bool isNew = false;
            if (shared && !m_shared.containsKey(key) && !m_excluded.containsKey(key)) {
                const QString target = QFileInfo(path).canonicalFilePath();
                if (target.isEmpty() || isInnerLink(canonical, name, target)
                    || sameOnDisk(m_rules.configDir, path) || holdsAppSecrets(m_rules.configDir, path))
                    continue;
                if (m_count + m_out.found.size() >= kFolderTreeCap) {
                    m_out.capped = true;
                    continue;
                }
                m_shared.add(path);
                m_out.found.append(path);
                isNew = true;
            }
            if (deep || isNew)
                visit(path, deep);
        }
        if (shared)
            for (const QString& d : m_sharedByParent.value(dirKey(dir)))
                if (!present.contains(dirKey(d)) && !QFileInfo::exists(d))
                    addGone(d);
    }

    /// With the shared folders below it, as far as a walk would add them again
    void addGone(const QString& dir)
    {
        m_out.gone.append(dir);
        for (const QString& d : m_sharedByParent.value(dirKey(dir)))
            addGone(d);
    }

    const SharedDirWalkRules& m_rules;
    DirIndex m_shared;
    DirIndex m_excluded;
    DirIndex m_roots;
    QStringList m_rootDirs;
    QStringList m_rootCanonicals;
    QHash<QString, QStringList> m_sharedByParent;
    QSet<QString> m_walked;
    qsizetype m_count;
    SharedDirWalk m_out;
};

} // namespace

QCborMap SharedDirsEdit::toCbor() const
{
    QCborMap map;
    map.insert(QStringLiteral("dirs"), QCborArray::fromStringList(dirs));
    if (base)
        map.insert(QStringLiteral("base"), QCborArray::fromStringList(*base));
    map.insert(QStringLiteral("recursive"), QCborArray::fromStringList(recursive));
    map.insert(QStringLiteral("unshared"), QCborArray::fromStringList(unshared));
    return map;
}

SharedDirsEdit SharedDirsEdit::fromCbor(const QCborMap& map)
{
    SharedDirsEdit edit;
    edit.dirs = toStringList(map.value(QStringLiteral("dirs")));
    if (const QCborValue base = map.value(QStringLiteral("base")); base.isArray())
        edit.base = toStringList(base);
    edit.recursive = toStringList(map.value(QStringLiteral("recursive")));
    edit.unshared = toStringList(map.value(QStringLiteral("unshared")));
    return edit;
}

SharedDirSet applySharedDirsEdit(const SharedDirSet& now, const SharedDirsEdit& edit)
{
    const DirIndex wanted(edit.dirs);
    const QStringList baseDirs = edit.base.value_or(now.dirs);
    const DirIndex base(baseDirs);

    QStringList removed;
    DirIndex removedIndex;
    for (const QString& d : baseDirs + edit.unshared)
        if (!wanted.contains(d) && removedIndex.add(d))
            removed.append(d);

    SharedDirSet next;
    DirIndex listed;
    if (edit.base)
        for (const QString& d : now.dirs)
            if (!removedIndex.contains(d) && listed.add(d))
                next.dirs.append(d);
    for (const QString& d : edit.dirs)
        if ((!edit.base || !base.contains(d)) && listed.add(d))
            next.dirs.append(d);

    next.recursive = now.recursive + edit.recursive;
    // shared with its subfolders again: what was unshared below before counts no more
    const DirIndex again(edit.recursive);
    for (const QString& d : now.excluded)
        if (!isBelowAny(dirKey(d), again))
            next.excluded.append(d);
    next.excluded += removed;
    prune(next);
    return next;
}

SharedDirWalk walkRecursiveDirs(const SharedDirSet& set, const SharedDirWalkRules& rules, const QStringList& scope)
{
    return Walker(set, rules).run(scope);
}

SharedDirSet applySharedDirWalk(const SharedDirSet& now, const SharedDirWalk& walk)
{
    const DirIndex gone(walk.gone);
    SharedDirSet next = now;
    next.dirs.removeIf([&gone](const QString& d) { return gone.contains(d); });
    next.dirs += walk.found;
    prune(next);
    return next;
}

} // namespace eMule
