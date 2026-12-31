#include "pch.h"
/// @file Ed3kProxyCacheView.cpp
/// @brief "Proxy cache" — implementation.

#include "panels/Ed3kProxyCacheView.h"

#include "app/IpcClient.h"
#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "utils/AsyncMessageBox.h"
#include "utils/DateTimeFormat.h"
#include "utils/FileDialogs.h"
#include "utils/StringUtils.h"
#include "utils/ViewSelection.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QCborMap>
#include <QDateTime>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Col { ColName, ColSize, ColHost, ColHave, ColLastUse, ColPinned, ColSeeded,
           ColUploaded, ColUsers, ColFetched, ColOnDisk };   // new ones last: saved layouts go by index
constexpr int kLinkRole = Qt::UserRole;
constexpr int kSizeRole = Qt::UserRole + 1;

QString when(qint64 s)
{
    return s > 0 ? toDisplayString(QDateTime::fromSecsSinceEpoch(s)) : QString();
}

} // namespace

Ed3kProxyCacheView::Ed3kProxyCacheView(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* list = new ListTreeWidget;
    m_list = list;
    m_list->setHeaderLabels({tr("Name"), tr("Size"), tr("Host"), tr("Have"), tr("Last use"), tr("Pinned"), tr("Seeded"),
                             tr("Uploaded"), tr("Uploaded To"), tr("Fetched"), tr("On Disk")});
    m_list->headerItem()->setToolTip(ColUploaded, tr("Bytes sent to ed3k users, from the cache too"));
    m_list->headerItem()->setToolTip(ColUsers, tr("Number of ed3k users who got some of the file"));
    m_list->headerItem()->setToolTip(ColFetched, tr("Bytes downloaded from the hoster for ed3k users"));
    m_list->headerItem()->setToolTip(ColOnDisk, tr("Space the file takes in the cache"));
    m_list->setRootIsDecorated(false);
    m_list->setAlternatingRowColors(true);
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setSortingEnabled(true);
    list->setDefaultSort(ColLastUse, Qt::DescendingOrder);
    list->bindColumns(QStringLiteral("ed3kProxyCache"), {260, 90, 130, 90, 130, 130, 70, 90, 80, 90, 90});
    list->setDescendingFirst({ColSize, ColHave, ColLastUse, ColPinned, ColUploaded, ColUsers, ColFetched, ColOnDisk});
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QTreeWidget::customContextMenuRequested, this, &Ed3kProxyCacheView::onContextMenu);
    layout->addWidget(m_list);
}

Ed3kProxyCacheView::~Ed3kProxyCacheView()
{
    holdPushes(false);
}

void Ed3kProxyCacheView::setIpcClient(IpcClient* ipc)
{
    if (m_ipc)
        disconnect(m_ipc, nullptr, this, nullptr);
    holdPushes(false);
    m_ipc = ipc;
    m_hold = m_ipc ? m_ipc->pushGroupHold(Ipc::PushGroupHoster) : nullptr;
    holdPushes(isVisible());
    if (!m_ipc)
        return;
    connect(m_ipc, &IpcClient::proxyCacheChanged, this, [this](const IpcMessage& msg) {
        if (!isVisible())
            return;   // the Hoster window's: fetched again on show
        showRows(msg.fieldMap(0).value(QStringLiteral("rows")).toArray());
    });
    connect(m_ipc, &IpcClient::connected, this, [this] {
        if (isVisible())
            refresh();
    });
}

void Ed3kProxyCacheView::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetProxyCache), [self = QPointer(this)](const IpcMessage& r) {
        if (self && r.fieldBool(0))
            self->showRows(r.fieldMap(1).value(QStringLiteral("rows")).toArray());
    });
}

void Ed3kProxyCacheView::showRows(const QCborArray& rows)
{
    m_rows = rows;
    const auto keyOf = [](const QTreeWidgetItem* it) -> QString {
        return it->data(ColName, kLinkRole).toString() + u'-' + QString::number(it->data(ColName, kSizeRole).toLongLong());
    };
    const ViewSelection selection = captureItemSelection(m_list, keyOf);
    m_list->setSortingEnabled(false);
    m_list->clear();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const auto& v : rows) {
        const QCborMap m = v.toMap();
        auto* item = new SortableTreeItem;
        const QString link = m.value(QStringLiteral("link")).toString();
        const qint64 size = m.value(QStringLiteral("size")).toInteger();
        item->setData(ColName, kLinkRole, link);
        item->setData(ColName, kSizeRole, size);
        const QString name = m.value(QStringLiteral("name")).toString();
        item->setText(ColName, name.isEmpty() ? link.left(16) : name);
        // the name is the hoster's claim (proxy.md §10.1)
        item->setToolTip(ColName, tr("As the hoster names it. Link id %1").arg(link));
        item->setText(ColSize, formatByteSize(size));
        item->setData(ColSize, SortRole, size);
        item->setTextAlignment(ColSize, Qt::AlignRight | Qt::AlignVCenter);
        item->setText(ColHost, m.value(QStringLiteral("host")).toString());
        const qint64 have = m.value(QStringLiteral("have")).toInteger();
        const qint64 total = std::max<qint64>(1, m.value(QStringLiteral("total")).toInteger());
        QString haveText = m.value(QStringLiteral("whole")).toBool() ? tr("Complete")
                                                                     : tr("%1 of %2 pieces").arg(have).arg(total);
        // a hoster open runs now (Hoster window: Show proxy cache)
        if (m.value(QStringLiteral("fetching")).toBool())
            haveText = tr("%1, fetching").arg(haveText);
        else if (const QString error = fetchErrorText(m.value(QStringLiteral("error")).toString());
                 !error.isEmpty() && !m.value(QStringLiteral("whole")).toBool())
            haveText += QStringLiteral(", ") + error;
        item->setToolTip(ColHave, haveText);
        item->setText(ColHave, haveText);
        item->setData(ColHave, SortRole, double(have) / double(total));
        const qint64 lastUse = m.value(QStringLiteral("lastUse")).toInteger();
        item->setText(ColLastUse, when(lastUse));
        item->setData(ColLastUse, SortRole, lastUse);
        const qint64 pinned = m.value(QStringLiteral("pinnedUntil")).toInteger();
        item->setText(ColPinned, pinned > now ? tr("until %1").arg(when(pinned)) : tr("No"));
        item->setData(ColPinned, SortRole, pinned > now ? pinned : 0);
        const bool seed = m.value(QStringLiteral("seed")).toBool();
        const bool rooted = !m.value(QStringLiteral("root")).toString().isEmpty();
        item->setText(ColSeeded, !seed ? tr("No") : rooted ? tr("Yes") : tr("When complete"));
        const auto number = [&](int col, const QString& field, bool bytes) {
            const qint64 n = m.value(field).toInteger();
            item->setText(col, bytes ? formatByteSize(n) : QString::number(n));
            item->setData(col, SortRole, n);
            item->setTextAlignment(col, Qt::AlignRight | Qt::AlignVCenter);
        };
        number(ColUploaded, QStringLiteral("uploaded"), true);
        number(ColUsers, QStringLiteral("users"), false);
        number(ColFetched, QStringLiteral("sold"), true);
        number(ColOnDisk, QStringLiteral("onDisk"), true);
        m_list->addTopLevelItem(item);
    }
    m_list->setSortingEnabled(true);
    restoreItemSelection(m_list, selection, keyOf);
}

QString Ed3kProxyCacheView::fetchErrorText(const QString& error)
{
    if (error.isEmpty())
        return {};
    if (error == u"captcha")
        return tr("captcha not solved");
    if (error == u"login")
        return tr("the hoster wants a login");
    if (error == u"quota")
        return tr("hoster limit reached");
    if (error == u"gone")
        return tr("file removed at the hoster");
    if (error == u"private")
        return tr("leads to a private address");
    if (error == u"plugin")
        return tr("the plugin cannot fetch it");
    return tr("error at the hoster");
}

void Ed3kProxyCacheView::addRowActions(QMenu* menu, const QString& link, qint64 size)
{
    const QCborMap row = rowOf(link, size);
    const bool have = !row.isEmpty();
    const bool seed = row.value(QStringLiteral("seed")).toBool();
    menu->addAction(seed ? tr("Stop Seeding") : tr("Seed"), this, [this, link, size, seed] { act(seed ? 3 : 2, link, size); })
        ->setEnabled(have);
    menu->addAction(tr("Export Copy..."), this, [this, link, size] { exportCopy(link, size); })
        ->setEnabled(have && row.value(QStringLiteral("whole")).toBool());
    menu->addSeparator();
    menu->addAction(tr("Remove"), this, [this, link, size] { remove(link, size); })->setEnabled(have);
}

void Ed3kProxyCacheView::act(int action, const QString& link, qint64 size, const QString& folder)
{
    IpcMessage req(IpcMsgType::ProxyCacheAction);
    req.append(qint64(action));
    req.append(link);
    req.append(qint64(size));
    if (action == 4)
        req.append(folder);
    if (m_sendHook) {
        m_sendHook(req);
        return;
    }
    if (!m_ipc)
        return;
    m_ipc->sendRequest(std::move(req), [self = QPointer(this)](const IpcMessage& r) {
        if (!self)
            return;
        if (!r.fieldBool(0)) {
            AsyncMessageBox::warning(self, tr("Proxy cache"), r.fieldMap(1).value(QStringLiteral("error")).toString());
            return;
        }
        self->refresh();
    });
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kProxyCacheView::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    holdPushes(true);
    refresh();
}

void Ed3kProxyCacheView::hideEvent(QHideEvent* event)
{
    QWidget::hideEvent(event);
    holdPushes(false);
}

void Ed3kProxyCacheView::holdPushes(bool on)
{
    if (!m_hold || on == m_held)
        return;
    m_held = on;
    m_hold(on);
}

void Ed3kProxyCacheView::onContextMenu(const QPoint& pos)
{
    QTreeWidgetItem* item = m_list->itemAt(pos);
    if (!item)
        return;
    QMenu menu(this);
    addRowActions(&menu, item->data(ColName, kLinkRole).toString(), item->data(ColName, kSizeRole).toLongLong());
    menu.exec(m_list->viewport()->mapToGlobal(pos));
}

QCborMap Ed3kProxyCacheView::rowOf(const QString& link, qint64 size) const
{
    for (const auto& v : m_rows) {
        const QCborMap m = v.toMap();
        if (m.value(QStringLiteral("link")).toString() == link && m.value(QStringLiteral("size")).toInteger() == size)
            return m;
    }
    return {};
}

void Ed3kProxyCacheView::exportCopy(const QString& link, qint64 size)
{
    // a user act: then an ordinary file, with the usual care (proxy.md §10.1)
    const QString folder = m_pickFolder ? m_pickFolder() : FileDialogs::folder(
        this, QStringLiteral("proxyCacheExport"), tr("Export a decrypted copy to"));
    if (!folder.isEmpty())
        act(4, link, size, folder);
}

void Ed3kProxyCacheView::remove(const QString& link, qint64 size)
{
    const QString name = rowOf(link, size).value(QStringLiteral("name")).toString();
    auto* box = new QMessageBox(QMessageBox::Question, tr("Proxy cache"),
                                tr("Remove \"%1\" from the proxy cache? Users who paid for it are served from the hoster "
                                   "again.")
                                    .arg(name),
                                QMessageBox::Yes | QMessageBox::No, this);
    box->setTextFormat(Qt::PlainText);   // the name is the hoster's
    box->setAttribute(Qt::WA_DeleteOnClose);
    connect(box, &QMessageBox::finished, this, [this, link, size](int r) {
        if (r == QMessageBox::Yes)
            act(1, link, size);
    });
    box->open();
}

} // namespace eMule
