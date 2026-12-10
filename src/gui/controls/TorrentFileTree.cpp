#include "pch.h"

/// @file TorrentFileTree.cpp
/// @brief A torrent's files as a folder tree.

#include "controls/TorrentFileTree.h"

#include "controls/SortableItems.h"
#include "utils/MenuUtils.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QCborMap>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>

#include <functional>
#include <utility>

namespace eMule::TorrentFileTree {

namespace {

/// folderItem() with folders under @p root, or top level when null
QTreeWidgetItem* folderUnder(QTreeWidget* tree, QTreeWidgetItem* root, const QString& path,
                             QHash<QString, QTreeWidgetItem*>& folders, Qt::ItemFlags extraFlags)
{
    if (auto* found = folders.value(path))
        return found;
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    QTreeWidgetItem* parent =
        slash > 0 ? folderUnder(tree, root, path.left(slash), folders, extraFlags) : root;
    auto* item = parent ? new SortableTreeItem(parent) : new SortableTreeItem(tree);
    item->setData(0, kFileIndexRole, -1);
    item->setData(0, kPathRole, path);
    item->setText(0, slash >= 0 ? path.mid(slash + 1) : path);
    item->setIcon(0, menuIcon("FolderOpen.ico"));
    item->setFlags(item->flags() | extraFlags);
    folders.insert(path, item);
    return item;
}

} // namespace

QTreeWidgetItem* folderItem(QTreeWidget* tree, const QString& path,
                            QHash<QString, QTreeWidgetItem*>& folders, Qt::ItemFlags extraFlags)
{
    return folderUnder(tree, nullptr, path, folders, extraFlags);
}

namespace {

/// The file rows of @p files under @p root (top level when null); @return count and total size
std::pair<int, qint64> addFiles(QTreeWidget* tree, QTreeWidgetItem* root, const QCborArray& files,
                                int nameColumn, int sizeColumn, bool checkable, const QList<int>& checked)
{
    QHash<QString, QTreeWidgetItem*> folders;
    QHash<QTreeWidgetItem*, qint64> folderSizes;
    const Qt::ItemFlags folderFlags =
        checkable ? Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate : Qt::ItemFlags{};
    int count = 0;
    qint64 total = 0;
    for (const auto& v : files) {
        const QCborMap f = v.toMap();
        if (f.value(QStringLiteral("pad")).toBool())
            continue;   // alignment padding, not a real file
        const QString path = f.value(QStringLiteral("path")).toString();
        const qint64 size = f.value(QStringLiteral("size")).toInteger();
        const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
        QTreeWidgetItem* parent =
            slash > 0 ? folderUnder(tree, root, path.left(slash), folders, folderFlags) : root;
        for (auto* p = parent; p && p != root; p = p->parent())
            folderSizes[p] += size;
        auto* item = parent ? new SortableTreeItem(parent) : new SortableTreeItem(tree);
        const int index = int(f.value(QStringLiteral("index")).toInteger());
        item->setData(0, kFileIndexRole, index);
        if (checkable) {
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(nameColumn, checked.isEmpty() || checked.contains(index) ? Qt::Checked
                                                                                        : Qt::Unchecked);
        }
        item->setText(nameColumn, slash >= 0 ? path.mid(slash + 1) : path);
        item->setToolTip(nameColumn, path);
        item->setText(sizeColumn, formatByteSize(size));
        item->setData(sizeColumn, SortRole, QVariant::fromValue(size));
        item->setTextAlignment(sizeColumn, Qt::AlignRight | Qt::AlignVCenter);
        ++count;
        total += size;
    }
    for (auto it = folderSizes.cbegin(); it != folderSizes.cend(); ++it) {
        it.key()->setText(sizeColumn, formatByteSize(it.value()));
        it.key()->setData(sizeColumn, SortRole, QVariant::fromValue(it.value()));
        it.key()->setTextAlignment(sizeColumn, Qt::AlignRight | Qt::AlignVCenter);
    }
    return {count, total};
}

/// Every file row under @p root, or in the whole tree when null
template <typename Fn>
void forEachFile(QTreeWidget* tree, QTreeWidgetItem* root, Fn&& fn)
{
    std::function<void(QTreeWidgetItem*)> walk = [&](QTreeWidgetItem* item) {
        if (item->data(0, kFileIndexRole).toInt() >= 0 && item->childCount() == 0)
            fn(item);
        for (int i = 0; i < item->childCount(); ++i)
            walk(item->child(i));
    };
    if (root) {
        for (int i = 0; i < root->childCount(); ++i)
            walk(root->child(i));
        return;
    }
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
        walk(tree->topLevelItem(i));
}

QList<int> checkedUnder(QTreeWidget* tree, QTreeWidgetItem* root, int column)
{
    QList<int> out;
    bool all = true;
    forEachFile(tree, root, [&](QTreeWidgetItem* item) {
        if (item->checkState(column) == Qt::Checked)
            out.append(item->data(0, kFileIndexRole).toInt());
        else
            all = false;
    });
    return all ? QList<int>{} : out;
}

bool anyUnder(QTreeWidget* tree, QTreeWidgetItem* root, int column)
{
    bool any = false;
    forEachFile(tree, root, [&](QTreeWidgetItem* item) { any = any || item->checkState(column) == Qt::Checked; });
    return any;
}

int fillTree(QTreeWidget* tree, const QCborArray& files, int nameColumn, int sizeColumn, bool checkable,
             const QList<int>& checked)
{
    tree->setSortingEnabled(false);
    tree->clear();
    const int count = addFiles(tree, nullptr, files, nameColumn, sizeColumn, checkable, checked).first;
    tree->setSortingEnabled(true);
    if (tree->topLevelItemCount() == 1)
        tree->expandToDepth(0);   // the torrent's own folder
    // only some files picked: open their folders, so the pick is in sight
    if (checkable && !checked.isEmpty()) {
        QTreeWidgetItem* first = nullptr;
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            if ((*it)->data(0, kFileIndexRole).toInt() < 0 || (*it)->checkState(nameColumn) != Qt::Checked)
                continue;
            for (auto* p = (*it)->parent(); p; p = p->parent())
                p->setExpanded(true);
            if (!first)
                first = *it;
        }
        if (first)
            tree->scrollToItem(first);
    }
    return count;
}

} // namespace

int fill(QTreeWidget* tree, const QCborArray& files, int nameColumn, int sizeColumn)
{
    return fillTree(tree, files, nameColumn, sizeColumn, false, {});
}

int fillCheckable(QTreeWidget* tree, const QCborArray& files, int nameColumn, int sizeColumn,
                  const QList<int>& checked)
{
    return fillTree(tree, files, nameColumn, sizeColumn, true, checked);
}

QList<int> checkedFiles(QTreeWidget* tree, int column)
{
    return checkedUnder(tree, nullptr, column);
}

bool anyChecked(QTreeWidget* tree, int column)
{
    return anyUnder(tree, nullptr, column);
}

int appendCheckable(QTreeWidgetItem* root, const QCborArray& files, int nameColumn, int sizeColumn)
{
    const auto [count, total] = addFiles(root->treeWidget(), root, files, nameColumn, sizeColumn, true, {});
    root->setText(sizeColumn, formatByteSize(total));
    root->setData(sizeColumn, SortRole, QVariant::fromValue(total));
    root->setTextAlignment(sizeColumn, Qt::AlignRight | Qt::AlignVCenter);
    return count;
}

QList<int> checkedFiles(QTreeWidgetItem* root, int column)
{
    return checkedUnder(root->treeWidget(), root, column);
}

bool anyChecked(QTreeWidgetItem* root, int column)
{
    return anyUnder(root->treeWidget(), root, column);
}

} // namespace eMule::TorrentFileTree
