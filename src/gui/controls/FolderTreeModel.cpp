#include "pch.h"
/// @file FolderTreeModel.cpp
/// @brief The core's folder tree, loaded on expand — implementation.

#include "controls/FolderTreeModel.h"

#include "utils/FolderLister.h"

#include <QApplication>
#include <QFont>
#include <QStyle>

#include <algorithm>
#include <utility>

namespace eMule {

struct FolderTreeModel::Node {
    QString label;
    QString path;
    QString key;          // dirKey(path)
    bool hasChildren = true;
    bool fetched = false;
    bool fetching = false;
    bool added = false;   // addRoot(): not in the drive list
    bool server = false;  // a NAS: no folder, its shares below (Finder Locations)
    Node* parent = nullptr;
    std::vector<std::unique_ptr<Node>> children;
};

FolderTreeModel::FolderTreeModel(IpcClient* ipc, bool checkable, QObject* parent)
    : QAbstractItemModel(parent)
    , m_ipc(ipc)
    , m_checkable(checkable)
    , m_root(std::make_unique<Node>())
{
    load(m_root.get());
}

FolderTreeModel::~FolderTreeModel() = default;

QModelIndex FolderTreeModel::index(int row, int column, const QModelIndex& parent) const
{
    const Node* p = nodeOf(parent);
    if (column != 0 || row < 0 || row >= int(p->children.size()))
        return {};
    return createIndex(row, 0, p->children[size_t(row)].get());
}

QModelIndex FolderTreeModel::parent(const QModelIndex& child) const
{
    if (!child.isValid())
        return {};
    return indexOf(nodeOf(child)->parent);
}

int FolderTreeModel::rowCount(const QModelIndex& parent) const
{
    return parent.column() > 0 ? 0 : int(nodeOf(parent)->children.size());
}

int FolderTreeModel::columnCount(const QModelIndex&) const
{
    return 1;
}

bool FolderTreeModel::hasChildren(const QModelIndex& parent) const
{
    const Node* n = nodeOf(parent);
    return n->fetched ? !n->children.empty() : n->hasChildren;
}

bool FolderTreeModel::canFetchMore(const QModelIndex& parent) const
{
    const Node* n = nodeOf(parent);
    return n->hasChildren && !n->fetched && !n->fetching;
}

void FolderTreeModel::fetchMore(const QModelIndex& parent)
{
    load(nodeOf(parent));
}

QVariant FolderTreeModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid())
        return {};
    const Node* n = nodeOf(index);
    switch (role) {
    case Qt::DisplayRole:
        return n->label;
    case Qt::ToolTipRole:
        return n->server ? n->label : QDir::toNativeSeparators(n->path);
    case PathRole:
        return n->path;
    case Qt::DecorationRole:
        if (n->server)
            return QApplication::style()->standardIcon(QStyle::SP_ComputerIcon);
        if (n->parent && n->parent->server)
            return QApplication::style()->standardIcon(QStyle::SP_DriveNetIcon);
        if (n->parent != m_root.get())
            return QApplication::style()->standardIcon(QStyle::SP_DirIcon);
        return QApplication::style()->standardIcon(n->added ? QStyle::SP_DriveNetIcon : QStyle::SP_DriveHDIcon);
    case Qt::CheckStateRole:
        if (m_checkable && !n->server)
            return m_checked.containsKey(n->key) ? Qt::Checked : Qt::Unchecked;
        break;
    case Qt::FontRole:
        if (m_checkable && hasCheckedBelow(n)) {
            QFont font;
            font.setBold(true);
            return font;
        }
        break;
    default:
        break;
    }
    return {};
}

bool FolderTreeModel::setData(const QModelIndex& index, const QVariant& value, int role)
{
    if (!m_checkable || role != Qt::CheckStateRole || !index.isValid() || nodeOf(index)->server)
        return false;
    const QString path = nodeOf(index)->path;
    if (value.toInt() == Qt::Checked) {
        m_checked.add(path);
        m_unchecked.remove(path);
        for (Walk& w : m_walks)
            w.dropped.remove(path);
    } else {
        m_checked.remove(path);
        m_unchecked.add(path);
        m_recursive.remove(path);
        for (Walk& w : m_walks)
            w.dropped.add(path);
    }
    emit dataChanged(index, index, {Qt::CheckStateRole});
    // the folders above gain or lose their bold (MFC UpdateParentItems)
    for (QModelIndex up = index.parent(); up.isValid(); up = up.parent())
        emit dataChanged(up, up, {Qt::FontRole});
    return true;
}

Qt::ItemFlags FolderTreeModel::flags(const QModelIndex& index) const
{
    if (!index.isValid())
        return Qt::NoItemFlags;
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (m_checkable && !nodeOf(index)->server)
        f |= Qt::ItemIsUserCheckable;
    return f;
}

QString FolderTreeModel::filePath(const QModelIndex& index) const
{
    return index.isValid() ? nodeOf(index)->path : QString();
}

void FolderTreeModel::setCheckedPaths(const QStringList& paths)
{
    // a new list: what a walk still brings belongs to the old one
    const bool wasWalking = walking();
    m_walks.clear();
    replaceChecks(paths);
    sharedDirsSent();
    if (wasWalking)
        emit walksDone();
}

void FolderTreeModel::checkPath(const QString& path)
{
    m_unchecked.remove(path);
    replaceChecks(SharedDirState::withTree(checkedPaths(), {path}, {}));
}

SharedDirsEdit FolderTreeModel::sharedDirsEdit() const
{
    return {.dirs = checkedPaths(), .base = m_base, .recursive = m_recursive.dirs(), .unshared = m_unchecked.dirs()};
}

void FolderTreeModel::sharedDirsSent()
{
    m_base = checkedPaths();
    m_recursive = {};
    m_unchecked = {};
}

void FolderTreeModel::sharedDirsNotTaken(const SharedDirsEdit& edit)
{
    m_base = edit.base.value_or(QStringList{});
    // what was clicked since wins
    for (const QString& dir : edit.recursive)
        if (m_checked.contains(dir))
            m_recursive.add(dir);
    for (const QString& dir : edit.unshared)
        if (!m_checked.contains(dir))
            m_unchecked.add(dir);
}

QStringList FolderTreeModel::checkedPaths() const
{
    return m_checked.dirs();
}

bool FolderTreeModel::isChecked(const QModelIndex& index) const
{
    return index.isValid() && !nodeOf(index)->server && m_checked.containsKey(nodeOf(index)->key);
}

bool FolderTreeModel::hasCheckedBelow(const QModelIndex& index) const
{
    return index.isValid() && hasCheckedBelow(nodeOf(index));
}

void FolderTreeModel::setSubtreeChecked(const QModelIndex& index, bool checked, const QStringList& refused)
{
    if (!m_checkable || !index.isValid() || nodeOf(index)->server)
        return;
    const QString path = nodeOf(index)->path;
    const QString key = nodeOf(index)->key;
    if (!checked) {
        for (Walk& w : m_walks)
            w.droppedTrees.append(key);
        dropChecksBelow(path);
        emit checksChanged();
        return;
    }
    const int id = ++m_lastWalk;
    m_walks.push_back({id, key, {}, {}});
    const QPersistentModelIndex row(index);
    emit loading(row, true);
    FolderLister::tree(m_ipc, path, this, [this, id, path, refused, row](const QStringList& tree) {
        emit loading(row, false);
        endWalk(id, path, tree, refused);
    });
}

void FolderTreeModel::reveal(const QString& path)
{
    m_revealKey = SharedDirState::dirKey(QDir::fromNativeSeparators(path));
    stepReveal();
}

void FolderTreeModel::addRoot(const QString& path, const QString& label)
{
    if (!m_root->fetched) {
        m_pendingRoots.append({path, label});
        return;
    }
    insertRoot(path, label);
}

void FolderTreeModel::removeRoot(const QString& path)
{
    const QString key = SharedDirState::dirKey(path);
    m_pendingRoots.removeIf([&key](const auto& r) { return SharedDirState::dirKey(r.first) == key; });
    auto& roots = m_root->children;
    const auto it = std::ranges::find_if(roots, [&key](const auto& n) {
        return n->added && SharedDirState::dirKey(n->path) == key;
    });
    if (it == roots.end())
        return;
    const int row = int(it - roots.begin());
    for (Walk& w : m_walks)
        w.droppedTrees.append(key);
    beginRemoveRows({}, row, row);
    roots.erase(it);
    endRemoveRows();
    dropChecksBelow(path);
    emit checksChanged();
}

bool FolderTreeModel::isAddedRoot(const QModelIndex& index) const
{
    return index.isValid() && nodeOf(index)->added && nodeOf(index)->parent == m_root.get();
}

// ---------------------------------------------------------------------------

FolderTreeModel::Node* FolderTreeModel::nodeOf(const QModelIndex& index) const
{
    return index.isValid() ? static_cast<Node*>(index.internalPointer()) : m_root.get();
}

QModelIndex FolderTreeModel::indexOf(const Node* node) const
{
    if (!node || node == m_root.get() || !node->parent)
        return {};
    const auto& siblings = node->parent->children;
    for (size_t i = 0; i < siblings.size(); ++i)
        if (siblings[i].get() == node)
            return createIndex(int(i), 0, const_cast<Node*>(node));
    return {};
}

void FolderTreeModel::load(Node* node)
{
    if (node->fetched || node->fetching)
        return;
    node->fetching = true;
    emit loading(indexOf(node), true);
    // nodes live as long as the model: a reset never drops them
    FolderLister::list(m_ipc, node->path, this, [this, node](bool, const QList<FolderEntry>& rows, const QString& home) {
        node->fetching = false;
        node->fetched = true;
        emit loading(indexOf(node), false);
        if (node == m_root.get() && !home.isEmpty()) {
            m_home = home;
            emit homeKnown(home);
        }
        if (!rows.isEmpty()) {
            // network shares go under a node of their server (roots only)
            std::vector<std::unique_ptr<Node>> fresh;
            for (const FolderEntry& e : rows) {
                Node* parent = node;
                if (!e.server.isEmpty()) {
                    const auto it = std::ranges::find_if(fresh, [&e](const auto& n) {
                        return n->server && n->label.compare(e.server, Qt::CaseInsensitive) == 0;
                    });
                    if (it != fresh.end()) {
                        parent = it->get();
                    } else {
                        auto server = std::make_unique<Node>();
                        server->label = e.server;
                        server->server = true;
                        server->fetched = true;
                        server->parent = node;
                        parent = server.get();
                        fresh.push_back(std::move(server));
                    }
                }
                auto child = std::make_unique<Node>();
                child->label = e.label;
                child->path = e.path;
                child->key = SharedDirState::dirKey(e.path);
                child->hasChildren = e.hasSubfolders;
                child->parent = parent;
                if (parent == node)
                    fresh.push_back(std::move(child));
                else
                    parent->children.push_back(std::move(child));
            }
            beginInsertRows(indexOf(node), 0, int(fresh.size()) - 1);
            for (auto& child : fresh)
                node->children.push_back(std::move(child));
            endInsertRows();
        } else if (node != m_root.get()) {
            const QModelIndex idx = indexOf(node);
            emit dataChanged(idx, idx);   // the arrow goes
        }
        if (node == m_root.get()) {
            m_windowsRoots = std::ranges::any_of(rows, [](const FolderEntry& e) { return isDriveRoot(e.path); });
            for (const auto& [path, label] : std::exchange(m_pendingRoots, {}))
                insertRoot(path, label);
            emit rootsLoaded();
        }
        stepReveal();
    });
}

void FolderTreeModel::stepReveal()
{
    if (m_revealKey.isEmpty())
        return;
    // deepest loaded folder at or above the target
    Node* best = m_root.get();
    for (Node* next = best; next;) {
        best = next;
        next = nullptr;
        qsizetype longest = -1;   // "/Volumes/X" before "/" on macOS
        // a server node is no folder: its shares count as the level's own
        std::vector<Node*> level;
        for (const auto& child : best->children) {
            if (!child->server)
                level.push_back(child.get());
            else
                for (const auto& share : child->children)
                    level.push_back(share.get());
        }
        for (Node* child : level) {
            const QString key = SharedDirState::dirKey(child->path);
            if (key == m_revealKey) {
                m_revealKey.clear();
                emit revealed(indexOf(child));
                return;
            }
            if (SharedDirState::isBelowKey(m_revealKey, key) && key.size() > longest) {
                next = child;
                longest = key.size();
            }
        }
    }
    if (best->fetched) {
        // not there: show the nearest folder above it
        m_revealKey.clear();
        if (best != m_root.get())
            emit revealed(indexOf(best));
        return;
    }
    load(best);
}

void FolderTreeModel::insertRoot(const QString& path, const QString& label)
{
    const QString key = SharedDirState::dirKey(path);
    auto& roots = m_root->children;
    if (std::ranges::any_of(roots, [&key](const auto& n) { return SharedDirState::dirKey(n->path) == key; }))
        return;
    // after the drives, by name among the added ones
    auto at = roots.end();
    for (auto it = roots.begin(); it != roots.end(); ++it)
        if ((*it)->added && (*it)->path.compare(path, Qt::CaseInsensitive) > 0) {
            at = it;
            break;
        }
    const int row = int(at - roots.begin());
    auto node = std::make_unique<Node>();
    node->label = label;
    node->path = path;
    node->key = key;
    node->added = true;
    node->parent = m_root.get();
    beginInsertRows({}, row, row);
    roots.insert(at, std::move(node));
    endInsertRows();
}

bool FolderTreeModel::hasCheckedBelow(const Node* node) const
{
    if (node->server)
        return std::ranges::any_of(node->children, [this](const auto& share) {
            return m_checked.containsKey(share->key) || m_checked.hasBelowKey(share->key);
        });
    return m_checked.hasBelowKey(node->key);
}

void FolderTreeModel::replaceChecks(const QStringList& paths)
{
    // the tree stays as it is; views re-read every check and keep what is expanded
    emit layoutAboutToBeChanged();
    m_checked = SharedDirState::DirIndex(paths);
    emit layoutChanged();
}

void FolderTreeModel::dropChecksBelow(const QString& path)
{
    const QStringList before = checkedPaths();
    const QStringList kept = SharedDirState::withoutDir(before, path, true);
    const SharedDirState::DirIndex keptIndex(kept);
    m_unchecked.add(path);
    for (const QString& d : before)
        if (!keptIndex.contains(d))
            m_unchecked.add(d);
    m_recursive = SharedDirState::DirIndex(SharedDirState::withoutDir(m_recursive.dirs(), path, true));
    replaceChecks(kept);
}

void FolderTreeModel::endWalk(int id, const QString& path, const QStringList& tree, const QStringList& refused)
{
    const auto it = std::ranges::find(m_walks, id, &Walk::id);
    if (it == m_walks.end())
        return;   // the list was replaced meanwhile
    const Walk walk = std::move(*it);
    m_walks.erase(it);

    QStringList found;
    found.reserve(tree.size());
    for (const QString& d : tree) {
        const QString key = SharedDirState::dirKey(d);
        const bool dropped = walk.dropped.containsKey(key)
            || std::ranges::any_of(walk.droppedTrees, [&key](const QString& top) {
                   return key == top || SharedDirState::isBelowKey(key, top);
               });
        if (!dropped)
            found.append(d);
    }
    replaceChecks(SharedDirState::withTree(checkedPaths(), found, refused));
    for (const QString& d : std::as_const(found))
        m_unchecked.remove(d);
    // new folders too from now on; not when cut: the core would add the rest
    if (tree.size() < kFolderTreeCap && isCheckedPath(path))
        m_recursive.add(path);
    emit checksChanged();
    if (tree.size() >= kFolderTreeCap)
        emit treeCut(path);   // may show a box: before anyone closes on walksDone
    if (!walking())
        emit walksDone();
}

} // namespace eMule
