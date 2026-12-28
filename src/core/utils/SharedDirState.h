#pragma once

/// @file SharedDirState.h
/// @brief Share state of a directory, worked out from the shared-directory list.
///
/// The folder tree and the Options directory tree both mark shared folders and the
/// folders above them; the core works on the same list (SharedDirSet). These are the
/// list questions behind that — ports of
/// MFC's FileSystemTreeIsShared / FileSystemTreeHasSharedSubdirectory
/// (srchybrid/SharedDirsTreeCtrl.cpp:774, :847). Header-only, Qt Core only.

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>

namespace eMule::SharedDirState {

/// QDir::cleanPath keeping a UNC path's leading "//" ("\\" too): off-Windows cleanPath
/// folds it to "/", and a GUI there shows a Windows core's network shares
[[nodiscard]] inline QString cleanDir(const QString& path)
{
    const auto isSep = [](QChar c) { return c == u'/' || c == u'\\'; };
    if (path.size() > 2 && isSep(path.at(0)) && isSep(path.at(1)) && !isSep(path.at(2)))
        return QStringLiteral("//") + QDir::cleanPath(path.mid(2).replace(u'\\', u'/'));
    return QDir::cleanPath(path);
}

/// Comparable form of a directory path: no trailing separator, case folded — the same
/// rule the core shares by (SharedFileList::pathKey).
[[nodiscard]] inline QString dirKey(const QString& path)
{
    return path.isEmpty() ? QString() : cleanDir(path).toCaseFolded();
}

/// Is @p childKey strictly below @p parentKey? Both are dirKey() values. Checked on
/// the separator, so "/a/bc" is not below "/a/b".
[[nodiscard]] inline bool isBelowKey(const QString& childKey, const QString& parentKey)
{
    if (parentKey.isEmpty() || childKey.size() <= parentKey.size()
        || !childKey.startsWith(parentKey))
        return false;
    return parentKey.endsWith(u'/') || childKey.at(parentKey.size()) == u'/';
}

/// Key of the folder right above @p key (a dirKey() value), empty at a root
/// ("/", "c:/", "//server/share")
[[nodiscard]] inline QString parentKey(const QString& key)
{
    const qsizetype i = key.lastIndexOf(u'/');
    if (i < 0 || i == key.size() - 1)
        return {};
    if (key.startsWith(QLatin1String("//")))
        return key.indexOf(u'/', 2) == i ? QString() : key.left(i);
    if (i == 0 || (i == 2 && key.at(1) == u':'))
        return key.left(i + 1);
    return key.left(i);
}

/// Lookups in a directory list without walking it: a shared drive has tens of
/// thousands of entries, and every visible tree row asks.
class DirIndex {
public:
    DirIndex() = default;
    explicit DirIndex(const QStringList& dirs)
    {
        for (const QString& d : dirs)
            add(d);
    }

    /// False when it is in already
    bool add(const QString& dir)
    {
        const QString key = dirKey(dir);
        if (key.isEmpty() || m_dirs.contains(key))
            return false;
        m_dirs.insert(key, dir);
        for (QString up = parentKey(key); !up.isEmpty(); up = parentKey(up))
            ++m_above[up];
        return true;
    }

    bool remove(const QString& dir)
    {
        const QString key = dirKey(dir);
        if (!m_dirs.remove(key))
            return false;
        for (QString up = parentKey(key); !up.isEmpty(); up = parentKey(up))
            if (const auto it = m_above.find(up); it != m_above.end() && --it.value() == 0)
                m_above.erase(it);
        return true;
    }

    [[nodiscard]] bool contains(const QString& dir) const { return containsKey(dirKey(dir)); }
    [[nodiscard]] bool hasBelow(const QString& dir) const { return hasBelowKey(dirKey(dir)); }
    [[nodiscard]] bool containsKey(const QString& key) const { return m_dirs.contains(key); }
    [[nodiscard]] bool hasBelowKey(const QString& key) const { return m_above.contains(key); }
    [[nodiscard]] bool isEmpty() const { return m_dirs.isEmpty(); }
    [[nodiscard]] QString dirOfKey(const QString& key) const { return m_dirs.value(key); }
    [[nodiscard]] QStringList dirs() const { return m_dirs.values(); }

private:
    QHash<QString, QString> m_dirs;   // key -> as listed
    QHash<QString, int> m_above;      // key of a folder -> entries below it
};

/// What the menu of a file-set node offers (MFC CSharedDirsTreeCtrl::OnContextMenu,
/// SharedDirsTreeCtrl.cpp:456-521). The commands act on every file the list shows.
struct FileSetMenuState {
    bool openFolder = false;
    bool remove = false;
    bool priority = false;
    bool details = false;
    bool comment = false;
    bool link = false;
};

/// @param fileCount    files the list shows for the node
/// @param allComplete  none of them is a part file
/// @param wideNode     "All Shared Files", "Incoming Files", "Incomplete Files" or
///                     "Shared Directories": MFC offers neither Delete nor Comment
///                     there, "to avoid that users get bad ideas"
/// @param hasFolder    the node stands for one folder that can be opened
[[nodiscard]] inline FileSetMenuState fileSetMenuState(int fileCount, bool allComplete, bool wideNode,
                                                       bool hasFolder)
{
    FileSetMenuState s;
    s.openFolder = hasFolder;
    s.remove = fileCount > 0 && allComplete && !wideNode;
    s.priority = fileCount > 0;
    s.details = fileCount > 0;
    s.comment = fileCount > 0 && !wideNode;
    s.link = fileCount > 0;
    return s;
}

/// Is @p path itself in @p dirs?
[[nodiscard]] inline bool isSharedDir(const QStringList& dirs, const QString& path)
{
    const QString key = dirKey(path);
    if (key.isEmpty())
        return false;
    for (const QString& d : dirs)
        if (dirKey(d) == key)
            return true;
    return false;
}

/// Is any entry of @p dirs strictly below @p path?
[[nodiscard]] inline bool hasSharedSubdir(const QStringList& dirs, const QString& path)
{
    const QString key = dirKey(path);
    for (const QString& d : dirs)
        if (isBelowKey(dirKey(d), key))
            return true;
    return false;
}

/// Is any entry of @p dirs at or below @p path?
[[nodiscard]] inline bool hasDirAtOrBelow(const QStringList& dirs, const QString& path)
{
    return isSharedDir(dirs, path) || hasSharedSubdir(dirs, path);
}

/// @p dirs without @p path and, with @p subdirs, everything below it. Works on the
/// list alone, so a folder that is gone from disk can still be unshared.
[[nodiscard]] inline QStringList withoutDir(const QStringList& dirs, const QString& path,
                                            bool subdirs)
{
    const QString key = dirKey(path);
    QStringList kept;
    for (const QString& d : dirs) {
        const QString k = dirKey(d);
        if (k == key || (subdirs && isBelowKey(k, key)))
            continue;
        kept.append(d);
    }
    return kept;
}

/// @p dirs with every folder of @p tree that is new to it, the @p refused ones
/// (config, incoming, temp: MFC IsShareableDirectory) left out
[[nodiscard]] inline QStringList withTree(const QStringList& dirs, const QStringList& tree,
                                          const QStringList& refused)
{
    const DirIndex no(refused);
    DirIndex listed(dirs);
    QStringList out = dirs;
    for (const QString& d : tree)
        if (!no.contains(d) && listed.add(d))
            out.append(d);
    return out;
}

namespace detail {

/// @p walked holds canonical paths already entered: a symlink back up the tree
/// (or two links to one folder) is walked once, not forever
template <typename Shareable>
void collectSubdirectories(const QString& dir, QStringList& dirs, QSet<QString>& listed,
                           QSet<QString>& walked, const Shareable& shareable)
{
    const QString canonical = QFileInfo(dir).canonicalFilePath();
    if (canonical.isEmpty() || walked.contains(canonical))
        return;   // dangling link or a loop
    walked.insert(canonical);

    if (!listed.contains(dirKey(dir)) && shareable(dir)) {
        dirs.append(dir);
        listed.insert(dirKey(dir));
    }
    // links followed like MFC, which skips only system folders (DirectoryTreeCtrl.cpp:299)
    const auto entries = QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot,
                                                 QDir::Name | QDir::IgnoreCase);
    for (const QFileInfo& fi : entries)
        if (!fi.fileName().startsWith(u'.') && fi.isReadable())
            collectSubdirectories(fi.absoluteFilePath(), dirs, listed, walked, shareable);
}

} // namespace detail

/// Adds @p root and every folder below it to @p dirs, skipping what is listed already,
/// what @p shareable refuses and hidden folders; follows symlinks (MFC ShareSubDirTree /
/// MarkChildren, srchybrid/DirectoryTreeCtrl.cpp:96, :170). Walks the disk.
/// @p root itself is skipped when @p shareable refuses it, its subfolders are not.
template <typename Shareable>
void collectSubdirectories(const QString& root, QStringList& dirs, const Shareable& shareable)
{
    QSet<QString> listed;
    for (const QString& d : dirs)
        listed.insert(dirKey(d));
    QSet<QString> walked;
    detail::collectSubdirectories(root, dirs, listed, walked, shareable);
}

/// For every entry of @p dirs its nearest ancestor that is in @p dirs too, or an empty
/// string for a top-level one. Keyed and valued by the entries as given.
[[nodiscard]] inline QHash<QString, QString> nearestSharedParents(const QStringList& dirs)
{
    const DirIndex index(dirs);
    QHash<QString, QString> parents;
    for (const QString& d : dirs) {
        QString up = parentKey(dirKey(d));
        while (!up.isEmpty() && !index.containsKey(up))
            up = parentKey(up);
        parents.insert(d, up.isEmpty() ? QString() : index.dirOfKey(up));
    }
    return parents;
}

} // namespace eMule::SharedDirState
