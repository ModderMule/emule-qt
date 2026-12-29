#include "pch.h"
/// @file TorrentFilesView.cpp
/// @brief The files of one torrent as a folder tree — implementation.

#include "controls/TorrentFilesView.h"

#include "app/IpcClient.h"
#include "controls/SortableItems.h"
#include "controls/TorrentFileTree.h"
#include "controls/TorrentListModel.h"   // torrentFilePriorityName, bar roles
#include "controls/TorrentProgressDelegate.h"
#include "utils/MenuUtils.h"
#include "utils/PathTree.h"
#include "utils/StatusBarNotifier.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QCborMap>
#include <QMenu>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <array>
#include <functional>
#include <utility>

namespace eMule {

namespace {

/// File index on a file row; -1 on a folder row
constexpr int kFileIndexRole = TorrentFileTree::kFileIndexRole;
/// Folder path on a folder row, raw values on the others
constexpr int kKeyRole = TorrentFileTree::kPathRole;

/// The priority levels of the Files menu, low to high.
constexpr std::array kPriorityLevels{0, 1, 4, 6, 7};

void setCell(QTreeWidgetItem* item, int column, const QString& text, const QVariant& sortKey = {},
             bool right = false)
{
    if (item->text(column) != text)
        item->setText(column, text);
    if (sortKey.isValid())
        item->setData(column, SortRole, sortKey);
    if (right)
        item->setTextAlignment(column, Qt::AlignRight | Qt::AlignVCenter);
}

QString percentText(double share)
{
    return QStringLiteral("%1%").arg(share * 100.0, 0, 'f', 1);
}

/// qBittorrent's Availability text: "N/A" below 0 (seeding)
QString availabilityText(double share)
{
    if (share < 0)
        return TorrentFilesView::tr("N/A");
    return share >= 1.0 ? QStringLiteral("100%") : percentText(share);
}

void forEachFile(QTreeWidgetItem* item, const std::function<void(QTreeWidgetItem*)>& fn)
{
    if (item->data(TorrentFilesView::FileName, kFileIndexRole).toInt() >= 0) {
        fn(item);
        return;
    }
    for (int i = 0; i < item->childCount(); ++i)
        forEachFile(item->child(i), fn);
}

} // namespace

TorrentFilesView::TorrentFilesView(const QString& headerKey, QWidget* parent)
    : ListTreeWidget(parent)
{
    setColumnCount(FileColCount);
    setHeaderLabels({tr("Name"), tr("Size"), tr("Progress"), tr("Download"), tr("Priority"),
                     tr("Availability")});
    headerItem()->setToolTip(FileAvailability, tr("Share of the file's pieces that connected peers have"));
    setAlternatingRowColors(true);
    setUniformRowHeights(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setSortingEnabled(true);
    setContextMenuPolicy(Qt::CustomContextMenu);
    setDescendingFirst({FileSize, FileProgress, FileAvailability});
    setItemDelegateForColumn(FileProgress, new TorrentFileProgressDelegate(this));
    bindColumns(headerKey, {360, 90, 80, 70, 80, 80});
    connect(this, &QWidget::customContextMenuRequested, this,
            &TorrentFilesView::onFilesContextMenu);
    connect(this, &QTreeWidget::itemChanged, this, &TorrentFilesView::onFileItemChanged);
}

void TorrentFilesView::setTorrentId(const QString& id)
{
    m_id = id;
    m_updating = true;
    clear();
    m_updating = false;
    m_shownFiles.reset();
    m_priorities.clear();
    m_root.clear();
    m_fileCount = 0;
}

QList<int> TorrentFilesView::prioritiesFromChecks() const
{
    QList<int> prio = m_priorities;
    for (int i = 0; i < topLevelItemCount(); ++i) {
        forEachFile(topLevelItem(i), [&prio](QTreeWidgetItem* item) {
            const int index = item->data(FileName, kFileIndexRole).toInt();
            if (index < 0 || index >= prio.size())
                return;
            const bool wanted = item->checkState(FileDownload) != Qt::Unchecked;
            if (!wanted)
                prio[index] = 0;
            else if (prio[index] == 0)
                prio[index] = 4;
        });
    }
    return prio;
}

void TorrentFilesView::applyFiles(const QCborArray& files, bool hasPeers, bool paused)
{
    // a seeding torrent of thousands of files: the same list every poll
    const size_t shown = qHashMulti(0x5eed, files, hasPeers, paused);
    if (m_shownFiles == shown)
        return;
    m_shownFiles = shown;
    // In place by file index / folder path, so selection and expansion survive
    QHash<int, QTreeWidgetItem*> existing;
    QHash<QString, QTreeWidgetItem*> folders;
    std::function<void(QTreeWidgetItem*)> collect = [&](QTreeWidgetItem* item) {
        const int index = item->data(FileName, kFileIndexRole).toInt();
        if (index >= 0)
            existing.insert(index, item);
        else
            folders.insert(item->data(0, kKeyRole).toString(), item);
        for (int i = 0; i < item->childCount(); ++i)
            collect(item->child(i));
    };
    for (int i = 0; i < topLevelItemCount(); ++i)
        collect(topLevelItem(i));
    const QSet<QTreeWidgetItem*> oldFolders(folders.cbegin(), folders.cend());

    int maxIndex = -1;
    for (const auto& v : files)
        maxIndex = std::max(maxIndex, int(v.toMap().value(QStringLiteral("index")).toInteger()));
    m_priorities = QList<int>(maxIndex + 1, 4);

    m_updating = true;
    setSortingEnabled(false);
    QSet<QTreeWidgetItem*> usedFolders;
    QSet<int> seen;
    // the torrent's own folder as the only row says nothing: show what is in it
    QStringList paths;
    for (const auto& v : files)
        if (const QCborMap f = v.toMap(); !f.value(QStringLiteral("pad")).toBool())
            paths.append(f.value(QStringLiteral("path")).toString());
    const qsizetype rootLength = commonRootLength(paths);
    m_root = paths.value(0).left(rootLength);
    for (const auto& v : files) {
        const QCborMap f = v.toMap();
        const int index = int(f.value(QStringLiteral("index")).toInteger());
        const int priority = int(f.value(QStringLiteral("priority")).toInteger(4));
        if (index >= 0 && index < m_priorities.size())
            m_priorities[index] = priority;
        if (f.value(QStringLiteral("pad")).toBool())
            continue;   // alignment padding, not a real file

        const QString fullPath = f.value(QStringLiteral("path")).toString();
        const QString path = fullPath.mid(rootLength);
        const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
        QTreeWidgetItem* parent = slash > 0 ? folderItem(path.left(slash), folders) : nullptr;
        for (auto* p = parent; p; p = p->parent())
            usedFolders.insert(p);

        seen.insert(index);
        QTreeWidgetItem* item = existing.value(index);
        if (item && item->parent() != parent) {
            delete item;   // moved: rebuilt below
            item = nullptr;
        }
        if (!item) {
            item = parent ? new SortableTreeItem(parent) : new SortableTreeItem(this);
            item->setData(FileName, kFileIndexRole, index);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        }
        const qint64 size = f.value(QStringLiteral("size")).toInteger();
        // #310: older cores sent done > size
        const qint64 done = std::clamp<qint64>(f.value(QStringLiteral("done")).toInteger(), 0, std::max<qint64>(size, 0));
        const double share = size > 0 ? double(done) / double(size) : 1.0;
        setCell(item, FileName, slash >= 0 ? path.mid(slash + 1) : path);
        item->setToolTip(FileName, fullPath);
        item->setData(FileSize, kKeyRole, size);
        item->setData(FileProgress, kKeyRole, done);
        const double avail = f.value(QStringLiteral("availability")).toDouble(-1.0);
        item->setData(FileAvailability, kKeyRole, avail);
        setCell(item, FileAvailability, availabilityText(avail), avail, true);
        setCell(item, FileSize, formatByteSize(size), QVariant::fromValue(size), true);
        setCell(item, FileProgress, percentText(share), share, true);
        item->setData(FileProgress, kTorrentBarRole, f.value(QStringLiteral("pieceMap")).toByteArray());
        item->setData(FileProgress, kTorrentBarLackRole, f.value(QStringLiteral("lackMap")).toByteArray());
        item->setData(FileProgress, kTorrentBarPercentRole, share * 100.0);
        item->setData(FileProgress, kTorrentBarPausedRole, paused || priority == 0);
        item->setData(FileProgress, kTorrentBarCompleteRole, done >= size);
        item->setData(FileProgress, kTorrentBarSourcesRole, hasPeers ? 1 : 0);
        item->setCheckState(FileDownload, priority > 0 ? Qt::Checked : Qt::Unchecked);
        item->setData(FileDownload, SortRole, priority > 0 ? 1 : 0);
        setCell(item, FilePriority, priority > 0 ? torrentFilePriorityName(priority) : QString(),
                priority);
        item->setForeground(FileName, priority == 0 ? QBrush(QColor(0x88, 0x88, 0x88)) : QBrush());
    }
    for (auto it = existing.cbegin(); it != existing.cend(); ++it)
        if (!seen.contains(it.key()))
            delete it.value();
    // only the topmost unused folder: deleting it takes its subfolders along. Picked
    // before any delete: in hash order a subfolder may come after its parent's delete
    QList<QTreeWidgetItem*> staleFolders;
    for (auto* folder : oldFolders)
        if (!usedFolders.contains(folder) && (!folder->parent() || usedFolders.contains(folder->parent())))
            staleFolders.append(folder);
    qDeleteAll(staleFolders);
    sumFolders();
    setSortingEnabled(true);
    m_updating = false;   // folders start collapsed

    int count = 0;
    for (const int i : std::as_const(seen))
        count += i >= 0 ? 1 : 0;
    m_fileCount = count;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

QString TorrentFilesView::folderOf(const QTreeWidgetItem* item) const
{
    const QTreeWidgetItem* folder = item->data(FileName, kFileIndexRole).toInt() >= 0 ? item->parent() : item;
    QString path = m_root + (folder ? folder->data(0, kKeyRole).toString() : QString());
    if (path.endsWith(u'/'))
        path.chop(1);
    return path;
}

QTreeWidgetItem* TorrentFilesView::folderItem(const QString& path,
                                              QHash<QString, QTreeWidgetItem*>& folders)
{
    return TorrentFileTree::folderItem(this, path, folders,
                                       Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
}

void TorrentFilesView::sumFolders()
{
    // post-order: sizes, progress and the check state of every folder from its files;
    // availability size-weighted over children that have one, as qBittorrent
    struct Sum {
        qint64 size = 0;
        qint64 done = 0;
        double availBytes = 0;   // availability × size
        qint64 availSize = 0;    // size of children with availability
    };
    std::function<void(QTreeWidgetItem*, Sum&)> sum = [&](QTreeWidgetItem* item, Sum& total) {
        if (item->data(FileName, kFileIndexRole).toInt() >= 0) {
            const qint64 size = item->data(FileSize, kKeyRole).toLongLong();
            const double avail = item->data(FileAvailability, kKeyRole).toDouble();
            total.size += size;
            total.done += item->data(FileProgress, kKeyRole).toLongLong();
            if (avail >= 0) {
                total.availBytes += avail * double(size);
                total.availSize += size;
            }
            return;
        }
        Sum s;
        for (int i = 0; i < item->childCount(); ++i)
            sum(item->child(i), s);
        const double share = s.size > 0 ? double(s.done) / double(s.size) : 1.0;
        const double avail = s.availSize > 0 ? std::min(1.0, s.availBytes / double(s.availSize)) : -1.0;
        setCell(item, FileSize, formatByteSize(s.size), QVariant::fromValue(s.size), true);
        setCell(item, FileProgress, percentText(share), share, true);
        setCell(item, FileAvailability, availabilityText(avail), avail, true);
        total.size += s.size;
        total.done += s.done;
        total.availBytes += s.availBytes;
        total.availSize += s.availSize;
    };
    for (int i = 0; i < topLevelItemCount(); ++i) {
        Sum s;
        sum(topLevelItem(i), s);
    }
}

void TorrentFilesView::onFilesContextMenu(const QPoint& pos)
{
    if (selectedItems().isEmpty())
        return;
    QMenu menu(this);
    // Preview: one file row, not a folder
    const QList<QTreeWidgetItem*> picked = selectedItems();
    const QVariant fileIndex = picked.size() == 1 ? picked.first()->data(FileName, kFileIndexRole) : QVariant{};
    if (fileIndex.isValid() && fileIndex.toInt() >= 0) {
        const QString name = picked.first()->text(FileName);
        menu.addAction(menuIcon("Preview.ico"), tr("Pre&view"), this,
                       [this, index = fileIndex.toInt(), name] { emit previewRequested(m_id, index, name); });
    }
    // the folder a file is in; a folder row: itself
    if (picked.size() == 1) {
        menu.addAction(menuIcon("FolderOpen.ico"), tr("Open Folder"), this,
                       [this, folder = folderOf(picked.first())] { emit openFolderRequested(m_id, folder); });
        menu.addSeparator();
    }
    auto* prio = menu.addMenu(menuIcon("FilePriority.ico"), tr("Priority"));
    for (const int level : kPriorityLevels) {
        const char* icon = level == 0  ? "Cancel.ico"
                           : level < 4 ? "PriorityLow.ico"
                           : level > 4 ? "PriorityHigh.ico"
                                       : "PriorityNormal.ico";
        prio->addAction(menuIcon(icon), torrentFilePriorityName(level), this,
                        [this, level] { setSelectedPriority(level); });
    }
    menu.addAction(menuIcon("Download.ico"), tr("Download"), this,
                   [this] { setSelectedPriority(4); });
    menu.addAction(menuIcon("Cancel.ico"), tr("Do Not Download"), this,
                   [this] { setSelectedPriority(0); });
    menu.addSeparator();
    menu.addAction(tr("Expand All"), this, &QTreeWidget::expandAll);
    menu.addAction(tr("Collapse All"), this, &QTreeWidget::collapseAll);
    menu.exec(viewport()->mapToGlobal(pos));
}

void TorrentFilesView::onFileItemChanged(QTreeWidgetItem* item, int column)
{
    Q_UNUSED(item);
    if (m_updating || column != FileDownload || m_checkSendQueued)
        return;
    m_shownFiles.reset();   // the core's answer decides what shows
    // A folder click changes every child: send once, after the burst
    m_checkSendQueued = true;
    QTimer::singleShot(0, this, [this] {
        m_checkSendQueued = false;
        sendPriorities(prioritiesFromChecks());
    });
}

void TorrentFilesView::setSelectedPriority(int priority)
{
    QList<int> prio = m_priorities;
    for (QTreeWidgetItem* selected : selectedItems()) {
        forEachFile(selected, [&prio, priority](QTreeWidgetItem* item) {
            const int index = item->data(FileName, kFileIndexRole).toInt();
            if (index >= 0 && index < prio.size())
                prio[index] = priority;
        });
    }
    sendPriorities(prio);
}

void TorrentFilesView::sendPriorities(const QList<int>& priorities)
{
    if (!m_ipc || !m_ipc->isConnected() || priorities.isEmpty() || priorities == m_priorities)
        return;
    QCborArray arr;
    for (const int p : priorities)
        arr.append(p);
    Ipc::IpcMessage msg(Ipc::IpcMsgType::SetTorrentFilePriorities);
    msg.append(m_id);
    msg.append(arr);
    m_ipc->sendRequest(std::move(msg), [this](const Ipc::IpcMessage& resp) {
        if (resp.isValid() && !resp.fieldBool(0))
            StatusBarNotifier::post(tr("Could not change the file priorities."));
        emit changed();
    });
}

} // namespace eMule
