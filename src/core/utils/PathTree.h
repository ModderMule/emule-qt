#pragma once

/// @file PathTree.h
/// @brief A flat list of '/' separated paths as a folder tree, for torrent file lists.

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

/// Length of the one folder that holds every path ("Album/"), its slash included; 0 = none.
[[nodiscard]] inline qsizetype commonRootLength(const QStringList& paths)
{
    if (paths.isEmpty())
        return 0;
    const qsizetype slash = paths.first().indexOf(u'/');
    if (slash <= 0)
        return 0;
    const QStringView root = QStringView(paths.first()).left(slash + 1);
    for (const QString& path : paths)
        if (!path.startsWith(root))
            return 0;
    return slash + 1;
}

struct PathTree {
    struct Node {
        QString name;          ///< last path component
        QString path;          ///< a folder's path below the common root; empty on a file
        int item = -1;         ///< index into the input paths; -1 = folder
        int parent = -1;       ///< node, -1 = top level
        int row = 0;           ///< place among its parent's children
        int depth = 0;
        QList<int> children;   ///< nodes
    };

    QList<Node> nodes;   ///< a parent always before its children
    QList<int> roots;    ///< top-level nodes

    [[nodiscard]] const QList<int>& childrenOf(int node) const { return node < 0 ? roots : nodes.at(node).children; }

    /// Tree of @p paths without their common root: the torrent's own folder as the only
    /// row says nothing. Children keep the order of the input.
    [[nodiscard]] static PathTree build(const QStringList& paths)
    {
        PathTree t;
        QHash<QString, int> folders;
        const qsizetype skip = commonRootLength(paths);
        const auto add = [&t](const QString& name, int parent) {
            const int id = int(t.nodes.size());
            Node n;
            n.name = name;
            n.parent = parent;
            n.row = int(t.childrenOf(parent).size());
            n.depth = parent < 0 ? 0 : t.nodes.at(parent).depth + 1;
            t.nodes.append(n);
            (parent < 0 ? t.roots : t.nodes[parent].children).append(id);
            return id;
        };
        for (qsizetype i = 0; i < paths.size(); ++i) {
            const QString path = paths.at(i).mid(skip);
            int parent = -1;
            qsizetype from = 0;
            for (qsizetype slash = path.indexOf(u'/'); slash >= 0; slash = path.indexOf(u'/', from)) {
                if (slash > from) {   // "a//b": no unnamed folder
                    const QString folder = path.left(slash);
                    const auto known = folders.constFind(folder);
                    if (known != folders.cend()) {
                        parent = known.value();
                    } else {
                        parent = add(path.mid(from, slash - from), parent);
                        t.nodes[parent].path = folder;
                        folders.insert(folder, parent);
                    }
                }
                from = slash + 1;
            }
            t.nodes[add(path.mid(from), parent)].item = int(i);
        }
        return t;
    }
};

} // namespace eMule
