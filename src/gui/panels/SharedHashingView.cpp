#include "pch.h"
/// @file SharedHashingView.cpp
/// @brief "Hashing" in the Shared Files window — implementation.

#include "panels/SharedHashingView.h"

#include "app/IpcClient.h"
#include "controls/AbstractListView.h"
#include "controls/PartBarPainter.h"
#include "controls/SortableItems.h"
#include "prefs/Preferences.h"
#include "utils/ClientIcons.h"
#include "utils/FileMissingNotice.h"
#include "utils/MenuUtils.h"
#include "utils/StatusBarNotifier.h"
#include "utils/StringUtils.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QApplication>
#include <QCborMap>
#include <QClipboard>
#include <QDir>
#include <QFileInfo>
#include <QHeaderView>
#include <QMenu>
#include <QPainter>
#include <QPointer>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Col { ColName, ColFolder, ColSize, ColProgress, ColStatus, ColNetworks };
static_assert(ColNetworks == SharedHashingView::kNetworksColumn);
constexpr int kPercentRole = Qt::UserRole;
constexpr int kPathRole = Qt::UserRole + 1;   ///< on ColName: the core's path
constexpr int kRefreshMs = 1000;
/// GetHashingFiles row `net`: the queue it is in (eD2K's, or ed3k's own)
enum Net { NetEd2k = 0, NetEd3k = 1 };
/// GetHashingFiles state
enum State { Reading = 0, OnWorker = 1, Waiting = 2, FullRehash = 3 };

/// The Progress column: MFC's simple completion bar with the percentage on top.
class HashProgressDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        painter->save();
        painter->fillRect(opt.rect, (opt.state & QStyle::State_Selected) ? opt.palette.highlight() : opt.palette.base());
        const QRect bar = opt.rect.adjusted(2, 2, -2, -2);
        if (bar.width() > 0 && bar.height() > 0) {
            paintSimpleBar(*painter, bar, index.data(kPercentRole).toDouble(), false);
            paintSimpleBarText(*painter, bar, opt.font, index.data(Qt::DisplayRole).toString(),
                               index.data(kPercentRole).toDouble(), false);
        }
        painter->restore();
    }

    [[nodiscard]] QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
    {
        return {option.rect.width(), std::max(option.fontMetrics.height() + 4, 16)};
    }
};

QString stateText(int state)
{
    switch (state) {
    case Reading:    return SharedHashingView::tr("Hashing");
    case OnWorker:   return SharedHashingView::tr("Next");
    case FullRehash: return SharedHashingView::tr("Waiting (rehash)");
    default:         return SharedHashingView::tr("Waiting");
    }
}

/// The networks of bit set @p nets (1 << Net), as the upload list draws them.
QList<TransferNet> hashNets(int nets)
{
    QList<TransferNet> list;
    if (nets & (1 << NetEd2k))
        list << TransferNet::Ed2k;
    if (nets & (1 << NetEd3k))
        list << TransferNet::Ed3k;
    return list;
}

} // namespace

SharedHashingView::SharedHashingView(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* list = new ListTreeWidget;
    m_list = list;
    m_list->setHeaderLabels({tr("File Name"), tr("Folder"), tr("Size"), tr("Progress"), tr("Status"), tr("Networks")});
    m_list->setRootIsDecorated(false);
    m_list->setAlternatingRowColors(true);
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setUniformRowHeights(true);
    m_list->setItemDelegateForColumn(ColProgress, new HashProgressDelegate(m_list));
    m_list->setSortingEnabled(true);
    list->setDefaultSort(ColStatus, Qt::AscendingOrder);   // the files being read on top
    list->bindColumns(QStringLiteral("sharedHashing"), {260, 260, 90, 140, 110, 60});
    list->setDescendingFirst({ColSize, ColProgress});
    layout->addWidget(m_list);

    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QTreeWidget::customContextMenuRequested, this, &SharedHashingView::onContextMenu);
    connect(m_list, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item) {
        if (item && m_ipc && m_ipc->isLocalConnection())
            openFile(item->data(ColName, kPathRole).toString());
    });

    m_timer = new QTimer(this);
    m_timer->setInterval(kRefreshMs);
    connect(m_timer, &QTimer::timeout, this, &SharedHashingView::refresh);
}

void SharedHashingView::setIpcClient(IpcClient* ipc)
{
    if (m_ipc)
        disconnect(m_ipc, nullptr, this, nullptr);
    m_ipc = ipc;
    m_busy = false;
    if (!m_ipc) {
        showRows({}, 0);
        return;
    }
    connect(m_ipc, &IpcClient::connected, this, [this] {
        m_busy = false;
        if (isVisible())
            refresh();
    });
    connect(m_ipc, &IpcClient::disconnected, this, [this] {
        m_busy = false;
        showRows({}, 0);
    });
}

void SharedHashingView::refresh()
{
    if (!m_ipc || !m_ipc->isConnected() || m_busy)
        return;
    m_busy = true;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetHashingFiles), [self = QPointer(this)](const IpcMessage& r) {
        if (!self)
            return;
        self->m_busy = false;
        if (!r.fieldBool(0))
            return;
        const QCborMap m = r.fieldMap(1);
        self->showRows(m.value(QStringLiteral("rows")).toArray(), m.value(QStringLiteral("total")).toInteger());
    });
}

void SharedHashingView::showRows(const QCborArray& rows, qint64 total)
{
    // in place: a full rebuild each second would lose scroll and selection.
    // Only what changed is written: of some thousand waiting rows one file progresses.
    const int sortColumn = m_list->header()->sortIndicatorSection();
    // off from the first change that can move a row: back on sorts all, once
    bool resort = false;
    const auto holdSort = [&] {
        if (!resort && m_list->isSortingEnabled()) {
            resort = true;
            m_list->setSortingEnabled(false);
        }
    };
    const auto setCell = [&](QTreeWidgetItem* item, int column, int role, const QVariant& value) {
        if (item->data(column, role) == value)
            return false;
        if (column == sortColumn)
            holdSort();
        item->setData(column, role, value);
        return true;
    };
    // path → networks hashing it: a file can be in eD2K's and ed3k's queue at once
    QHash<QString, int> seen;
    seen.reserve(rows.size());
    for (const auto& v : rows) {
        const QCborMap m = v.toMap();
        const QString path = m.value(QStringLiteral("path")).toString();
        if (path.isEmpty())
            continue;
        const int net = 1 << std::clamp<int>(static_cast<int>(m.value(QStringLiteral("net")).toInteger()), NetEd2k, NetEd3k);
        if (const auto it = seen.find(path); it != seen.end()) {
            *it |= net;   // the first row's progress stays
            continue;
        }
        seen.insert(path, net);
        QTreeWidgetItem*& item = m_items[path];
        if (!item) {
            item = new SortableTreeItem;
            const qsizetype slash = path.lastIndexOf(u'/');
            item->setText(ColName, path.mid(slash + 1));
            item->setText(ColFolder, QDir::toNativeSeparators(path.left(std::max<qsizetype>(slash, 0))));
            item->setToolTip(ColName, QDir::toNativeSeparators(path));
            item->setData(ColName, kPathRole, path);
            item->setTextAlignment(ColSize, Qt::AlignRight | Qt::AlignVCenter);
            holdSort();
            m_list->addTopLevelItem(item);
        }
        const qint64 size = m.value(QStringLiteral("size")).toInteger();
        const qint64 done = m.value(QStringLiteral("done")).toInteger();
        const int state = static_cast<int>(m.value(QStringLiteral("state")).toInteger());
        const double percent = size > 0 ? 100.0 * static_cast<double>(std::min(done, size)) / static_cast<double>(size) : 0.0;
        if (setCell(item, ColSize, SortRole, size))
            item->setText(ColSize, formatByteSize(size));
        if (setCell(item, ColProgress, SortRole, percent)) {
            item->setText(ColProgress, QStringLiteral("%1%").arg(formatPercent(percent)));
            item->setData(ColProgress, kPercentRole, percent);
        }
        if (setCell(item, ColStatus, SortRole, state))
            item->setText(ColStatus, stateText(state));
    }
    for (const auto& [path, nets] : seen.asKeyValueRange()) {
        QTreeWidgetItem* item = m_items.value(path);
        const QList<TransferNet> list = hashNets(nets);
        if (!item)
            continue;
        // names or icons: the option may have changed since
        const bool shownAsSet = item->text(ColNetworks).isEmpty() != thePrefs.showNetworkNames();
        if (!setCell(item, ColNetworks, SortRole, transferNetsText(list)) && shownAsSet)
            continue;
        for (const int role : {Qt::DecorationRole, Qt::DisplayRole, Qt::ToolTipRole})
            item->setData(ColNetworks, role, transferNetsCell(list, role));
    }
    for (auto it = m_items.begin(); it != m_items.end();) {
        if (seen.contains(it.key())) {
            ++it;
            continue;
        }
        delete it.value();
        it = m_items.erase(it);
    }
    if (resort)
        m_list->setSortingEnabled(true);
    emit totalChanged(total);
}

void SharedHashingView::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    refresh();
    m_timer->start();
}

void SharedHashingView::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    m_timer->stop();
}

QStringList SharedHashingView::selectedPaths() const
{
    QStringList paths;
    for (const QTreeWidgetItem* item : m_list->selectedItems())
        paths << item->data(ColName, kPathRole).toString();
    return paths;
}

void SharedHashingView::onContextMenu(const QPoint& pos)
{
    if (QTreeWidgetItem* item = m_list->itemAt(pos); item && !item->isSelected())
        m_list->setCurrentItem(item);
    const QStringList paths = selectedPaths();
    if (paths.isEmpty())
        return;
    // the core's paths: only on this machine with a local core
    const bool local = m_ipc && m_ipc->isLocalConnection();
    const bool single = paths.size() == 1;

    QMenu menu(this);
    auto* open = menu.addAction(menuIcon("FileOpen.ico"), tr("&Open File"), this,
                                [this, p = paths.front()] { openFile(p); });
    open->setEnabled(single && local);
    setMenuDefaultAction(&menu, open->isEnabled() ? open : nullptr);
    menu.addAction(menuIcon("FolderOpen.ico"), tr("Open Folder"), this, [this, p = paths.front()] {
        whenLocalFile(this, p, {}, [this, p] { openLocal(this, QFileInfo(p).absolutePath()); });
    })->setEnabled(single && local);
    menu.addSeparator();
    menu.addAction(tr("Copy File Name"), this, [paths] {
        QStringList names;
        for (const QString& p : paths)
            names << QFileInfo(p).fileName();
        QApplication::clipboard()->setText(names.join(u'\n'));
    });
    menu.addAction(tr("Copy Path"), this, [paths] {
        QStringList native;
        for (const QString& p : paths)
            native << QDir::toNativeSeparators(p);
        QApplication::clipboard()->setText(native.join(u'\n'));
    });
    menu.addSeparator();
    menu.addAction(menuIcon("ListRemove.ico"), tr("Unshare"), this, [this, paths] { unshare(paths); })
        ->setEnabled(m_ipc && m_ipc->isConnected());
    menu.exec(m_list->viewport()->mapToGlobal(pos));
}

void SharedHashingView::openFile(const QString& path) const
{
    if (!path.isEmpty())
        whenLocalFile(this, path, {}, [this, path] { openLocal(this, path); });
}

void SharedHashingView::unshare(const QStringList& paths)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // a waiting file leaves the queue at once; the one being read finishes, unshared
    for (const QString& path : paths) {
        IpcMessage req(IpcMsgType::SetFileShared);
        req.append(path);
        req.append(false);
        m_ipc->sendRequest(std::move(req), [self = QPointer(this)](const IpcMessage& resp) {
            if (!self || !resp.isValid())
                return;
            if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
                StatusBarNotifier::post(tr("Could not unshare that file"));
            self->refresh();
        });
    }
}

} // namespace eMule
