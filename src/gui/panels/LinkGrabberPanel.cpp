/// @file LinkGrabberPanel.cpp
/// @brief The Link Grabber tab — implementation.

#include "pch.h"
#include "panels/LinkGrabberPanel.h"
#include "panels/HosterPriority.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/ActionSidebar.h"
#include "dialogs/AddLinksDialog.h"
#include "dialogs/FolderPickerDialog.h"
#include "utils/AsyncMessageBox.h"
#include "utils/Clipboard.h"
#include "utils/FileTypeIcons.h"
#include "utils/HosterHostsDelegate.h"
#include "utils/HosterIcons.h"
#include "utils/HosterLinkStatus.h"
#include "utils/ListActivation.h"
#include "utils/MenuUtils.h"
#include "utils/StringUtils.h"
#include "utils/ViewSelection.h"
#include "IpcMessage.h"
#include "prefs/Preferences.h"
#include "utils/ArgStr.h"
#include "utils/AddedOrderColumn.h"

#include <QApplication>
#include <QCborArray>
#include <QCheckBox>
#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QCursor>
#include <QMenu>
#include <QMessageBox>
#include <QSet>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>


namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Column { ColName, ColSize, ColHoster, ColStatus, ColSource, ColNumber, ColFolder, ColQuality, ColPriority, ColCount };   // append only: saved layouts

/// ColName data: the link id (0 on a package row) and the package id of a package row
constexpr int kLinkIdRole = Qt::UserRole + 1;
constexpr int kPackageIdRole = Qt::UserRole + 2;
/// ColHoster: the hosts whose favicon, flag and name HosterHostsDelegate draws
constexpr int kHostsRole = Qt::UserRole + 3;

/// Opening more than this in the browser asks first.
constexpr int kOpenWithoutAsking = 5;

/// Sorts numbers by the value kept in UserRole, text otherwise.
class GrabberRow : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;
    bool operator<(const QTreeWidgetItem& other) const override
    {
        const int col = treeWidget() ? treeWidget()->sortColumn() : 0;
        const QVariant a = data(col, Qt::UserRole);
        const QVariant b = other.data(col, Qt::UserRole);
        if (a.isValid() && b.isValid())
            return a.toDouble() < b.toDouble();
        return text(col).localeAwareCompare(other.text(col)) < 0;
    }
};

QList<qint64> idsOf(const QCborArray& a)
{
    QList<qint64> out;
    for (const QCborValue& v : a)
        out << v.toInteger();
    return out;
}

QCborArray toCbor(const QList<qint64>& ids)
{
    QCborArray a;
    for (const qint64 id : ids)
        a.append(id);
    return a;
}

QStringList lines(const QString& text)
{
    QStringList out;
    for (const QString& l : text.split(QLatin1Char('\n')))
        if (const QString t = l.trimmed(); !t.isEmpty())
            out << t;
    return out;
}

} // namespace

LinkGrabberPanel::LinkGrabberPanel(QWidget* parent)
    : QWidget(parent)
{
    auto* outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    createSidebar();
    outer->addWidget(m_sidebar);
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(4, 4, 4, 4);
    outer->addLayout(layout, 1);

    auto* bar = new QHBoxLayout;
    auto* title = new QLabel(tr("Link Grabber"), this);
    QFont f = title->font();
    f.setBold(true);
    title->setFont(f);
    bar->addWidget(title);
    m_statusLabel = new QLabel(this);
    bar->addWidget(m_statusLabel, 1);
    m_findCheck = new QCheckBox(tr("Find links on ed3k"), this);
    m_findCheck->setObjectName(QStringLiteral("grabberFindOnEd3k"));
    m_findCheck->setToolTip(tr("Asks the ed3k network which files are behind links and folder links. Known files also come "
                               "from ed3k users. Off: no link is looked up, for downloads too."));
    m_findCheck->setChecked(true);
    connect(m_findCheck, &QCheckBox::clicked, this, &LinkGrabberPanel::findOnEd3kClicked);
    bar->addWidget(m_findCheck);
    layout->addLayout(bar);

    m_tree = new ListTreeWidget(this);
    m_tree->setColumnCount(ColCount);
    m_tree->setHeaderLabels({tr("File Name"), tr("Size"), tr("Hoster"), tr("Status"), tr("Link"), tr("Number"),
                             tr("Download folder"), tr("Quality"), tr("Priority")});
    m_tree->headerItem()->setToolTip(ColPriority, tr("Which queued download starts first (Default: its package's); the downloads keep it"));
    m_tree->headerItem()->setToolTip(ColQuality, tr("Media links: the quality downloaded (double-click to change)"));
    m_tree->headerItem()->setToolTip(ColNumber, tr("The order the links were added in"));
    m_tree->headerItem()->setToolTip(ColFolder, tr("Empty: the default download folder"));
    m_tree->setRootIsDecorated(true);
    m_tree->setUniformRowHeights(true);
    m_tree->setSortingEnabled(true);
    m_tree->sortByColumn(ColName, Qt::AscendingOrder);
    m_sortHold.setView(m_tree);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(m_tree, 1);
    const int savedColumns = theUiState.headerStateSectionCount(QStringLiteral("linkGrabberList"));
    m_tree->bindColumns(QStringLiteral("linkGrabberList"), {320, 0, 0, 0, 0, 0, 220, 200, 0}, {ColFolder});
    placeAddedOrderColumn(m_tree, QStringLiteral("linkGrabberList"), ColNumber, ColStatus, savedColumns);
    m_tree->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_tree->header()->setStretchLastSection(true);
    // favicon + server flag before each hoster, as on the Downloads tab
    m_hostsDelegate = new HosterHostsDelegate(m_tree, [this](const QString& host) {
        HosterIcons* icons = HosterIcons::of(m_ipc);
        return icons ? icons->iconWithFlag(host) : QIcon();
    }, kHostsRole, -1, 1);
    m_tree->setItemDelegateForColumn(ColHoster, m_hostsDelegate);

    // the user's own expand/collapse wins over the link count rule
    const auto userToggled = [this](QTreeWidgetItem* row, bool on) {
        if (m_filling || row->parent())
            return;
        if (const qint64 id = row->data(ColName, kPackageIdRole).toLongLong(); id != 0)
            m_userExpanded.insert(id, on);
    };
    connect(m_tree, &QTreeWidget::itemExpanded, this, [userToggled](QTreeWidgetItem* row) { userToggled(row, true); });
    connect(m_tree, &QTreeWidget::itemCollapsed, this, [userToggled](QTreeWidgetItem* row) { userToggled(row, false); });
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this, &LinkGrabberPanel::updateActions);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &LinkGrabberPanel::showContextMenu);
    connect(m_tree, &QTreeWidget::itemChanged, this, &LinkGrabberPanel::onItemChanged);
    // a media link's Quality cell: its choices, as JD's Variant column
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* row, int column) {
        const qint64 id = row ? row->data(ColName, kLinkIdRole).toLongLong() : 0;
        if (column != ColQuality || id == 0 || m_links.value(id).value(QStringLiteral("variants")).toArray().isEmpty())
            return;
        QMenu menu(this);
        addQualityMenu(&menu, id);
        menu.exec(QCursor::pos());
    });

    ListKeyHandlers keys;
    keys.activate = [this](const QModelIndex&) { confirm(selectedPackageIds(), selectedLinkIds()); };
    keys.remove = [this] { removeSelection(); };
    keys.rename = [this] { renamePackage(); };
    keys.copy = [this] { copyLinks(); };
    keys.paste = [this] {
        if (const QString text = QApplication::clipboard()->text(); !text.trimmed().isEmpty())
            grab(text, tr("Clipboard"));
    };
    keys.find = true;
    keys.expandKeys = true;
    keys.escapeDeselects = true;
    bindListKeys(m_tree, std::move(keys));
    m_sidebar->addFind(m_tree);
    setCrawling(0);
}

LinkGrabberPanel::~LinkGrabberPanel() = default;

void LinkGrabberPanel::setIpcClient(IpcClient* ipc)
{
    m_ipc = ipc;
    if (!m_ipc)
        return;
    m_hostsDelegate->follow(m_ipc);
    connect(m_ipc, &IpcClient::connected, this, &LinkGrabberPanel::refresh);
    connect(m_ipc, &IpcClient::linkGrabberChanged, this, [this](const IpcMessage& msg) {
        const QCborMap m = msg.fieldMap(0);
        apply(m, m.value(QStringLiteral("all")).toBool());
    });
    if (m_ipc->isConnected())
        refresh();
}

void LinkGrabberPanel::setFindOnEd3k(bool on)
{
    m_findCheck->setChecked(on);
}

void LinkGrabberPanel::promptAddLinks(const QStringList& prefill)
{
    // nothing handed in: the clipboard's http(s) links, if any
    GrabberAddLinksDialog dlg(prefill.isEmpty() ? Clipboard::httpLinksIn(Clipboard::text()) : prefill, m_deep, m_ipc, this);
    // OK waits for the core: a refusal stays in the dialog, the inputs kept for another try
    dlg.setSubmit([&dlg] {
        return grabRequest(dlg.linksText(), tr("Add Links"), dlg.deepCrawl(), dlg.packageName(), dlg.passwords(),
                           false, dlg.addPaused(), dlg.downloadDir(), true);
    });
    dlg.exec();
}

void LinkGrabberPanel::grab(const QString& text, const QString& source, bool deep, const QString& package,
                            const QStringList& passwords, bool clipboard, bool paused, const QString& destDir,
                            bool remember)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Link Grabber"), tr("Not connected to the eMule core."));
        return;
    }
    QPointer<LinkGrabberPanel> self(this);
    m_ipc->sendRequest(grabRequest(text, source, deep, package, passwords, clipboard, paused, destDir, remember),
                       [self, clipboard](const IpcMessage& r) {
                           // the clipboard asks quietly: a copied text without new links is no error
                           if (self && r.isValid() && !clipboard)
                               if (const QString error = AddLinksDialog::replyError(r); !error.isEmpty())
                                   AsyncMessageBox::warning(self, tr("Link Grabber"), error);
                       });
}

// ---- private ----

void LinkGrabberPanel::refresh()
{
    if (!m_ipc)
        return;
    QPointer<LinkGrabberPanel> self(this);
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetLinkGrabber), [self](const IpcMessage& r) {
        if (self && r.isValid() && r.fieldBool(0))
            self->apply(r.fieldMap(1), true);
    });
}

void LinkGrabberPanel::apply(const QCborMap& m, bool all)
{
    m_filling = true;
    m_sortHold.hold();   // sorted once per loop turn, not per push
    const auto keyOf = [](const QTreeWidgetItem* row) {
        const qint64 link = row->data(ColName, kLinkIdRole).toLongLong();
        return link != 0 ? QStringLiteral("l%1").arg(link)
                         : QStringLiteral("p%1").arg(row->data(ColName, kPackageIdRole).toLongLong());
    };
    ViewSelection selection;
    if (all) {
        selection = captureItemSelection(m_tree, keyOf);
        m_tree->clear();
        m_packages.clear();
        m_links.clear();
        m_packageRows.clear();
        m_linkRows.clear();
        if (m.contains(QStringLiteral("deep")))
            m_deep = m.value(QStringLiteral("deep")).toBool();
    }
    QSet<qint64> touched;
    for (const QCborValue& v : m.value(QStringLiteral("packages")).toArray()) {
        upsertPackage(v.toMap());
        touched.insert(v.toMap().value(QStringLiteral("id")).toInteger());
    }
    for (const QCborValue& v : m.value(QStringLiteral("links")).toArray()) {
        const QCborMap k = v.toMap();
        // a link that moved: its old package's sums too
        if (const auto old = m_links.constFind(k.value(QStringLiteral("id")).toInteger()); old != m_links.cend())
            touched.insert(old->value(QStringLiteral("packageId")).toInteger());
        upsertLink(k);
        touched.insert(k.value(QStringLiteral("packageId")).toInteger());
    }
    for (const qint64 id : idsOf(m.value(QStringLiteral("removedLinks")).toArray())) {
        touched.insert(m_links.value(id).value(QStringLiteral("packageId")).toInteger());
        removeLink(id);
    }
    for (const qint64 id : idsOf(m.value(QStringLiteral("removedPackages")).toArray())) {
        touched.remove(id);
        removePackage(id);
    }
    for (const qint64 id : std::as_const(touched))
        updatePackage(id);
    // links came, went or moved: numbered again
    if (all || !m.value(QStringLiteral("links")).toArray().isEmpty()
        || !m.value(QStringLiteral("removedLinks")).toArray().isEmpty()
        || !m.value(QStringLiteral("removedPackages")).toArray().isEmpty())
        numberInAddedOrder(m_linkRows, m_packageRows, ColNumber);
    if (all)
        restoreItemSelection(m_tree, selection, keyOf);
    m_filling = false;
    setCrawling(int(m.value(QStringLiteral("crawling")).toInteger()));
}

void LinkGrabberPanel::upsertPackage(const QCborMap& p)
{
    const qint64 id = p.value(QStringLiteral("id")).toInteger();
    if (id == 0)
        return;
    m_packages.insert(id, p);
    QTreeWidgetItem* row = m_packageRows.value(id);
    if (!row) {
        row = new GrabberRow(m_tree);
        row->setData(ColName, kPackageIdRole, id);
        row->setIcon(ColName, menuIcon("FolderOpen.ico"));
        m_packageRows.insert(id, row);   // expanded by updatePackage()
    }
    row->setToolTip(ColSource, p.value(QStringLiteral("source")).toString());
    row->setText(ColSource, p.value(QStringLiteral("source")).toString());
    updatePackage(id);
}

void LinkGrabberPanel::upsertLink(const QCborMap& k)
{
    const qint64 id = k.value(QStringLiteral("id")).toInteger();
    const qint64 pkg = k.value(QStringLiteral("packageId")).toInteger();
    QTreeWidgetItem* parent = m_packageRows.value(pkg);
    if (id == 0 || !parent)
        return;
    m_links.insert(id, k);
    QTreeWidgetItem* row = m_linkRows.value(id);
    if (row && row->parent() != parent) {
        // moved to another package
        if (QTreeWidgetItem* old = row->parent())
            old->removeChild(row);
        parent->addChild(row);
    }
    if (!row) {
        row = new GrabberRow(parent);
        row->setData(ColName, kLinkIdRole, id);
        m_linkRows.insert(id, row);
    }
    fillLink(row, k);
}

void LinkGrabberPanel::removeLink(qint64 id)
{
    m_links.remove(id);
    delete m_linkRows.take(id);
}

void LinkGrabberPanel::removePackage(qint64 id)
{
    m_packages.remove(id);
    m_userExpanded.remove(id);
    QTreeWidgetItem* row = m_packageRows.take(id);
    if (!row)
        return;
    // its links went with it
    for (int i = row->childCount() - 1; i >= 0; --i) {
        const qint64 link = row->child(i)->data(ColName, kLinkIdRole).toLongLong();
        m_links.remove(link);
        m_linkRows.remove(link);
    }
    delete row;
}

void LinkGrabberPanel::updatePackage(qint64 id)
{
    QTreeWidgetItem* row = m_packageRows.value(id);
    if (!row)
        return;
    const QCborMap p = m_packages.value(id);
    qint64 size = 0;
    int online = 0, offline = 0, checking = 0;
    QStringList hosts;
    for (int i = 0; i < row->childCount(); ++i) {
        const QCborMap k = m_links.value(row->child(i)->data(ColName, kLinkIdRole).toLongLong());
        size += k.value(QStringLiteral("size")).toInteger();
        switch (int(k.value(QStringLiteral("status")).toInteger())) {
        case gui::LinkOnline: ++online; break;
        case gui::LinkOffline: ++offline; break;
        case gui::LinkChecking: ++checking; break;
        default: break;
        }
        if (const QString h = k.value(QStringLiteral("host")).toString(); !h.isEmpty() && !hosts.contains(h))
            hosts << h;
    }
    const bool was = m_filling;
    m_filling = true;
    const QString folder = QDir::toNativeSeparators(p.value(QStringLiteral("destDir")).toString());
    const auto setFolder = [&folder](QTreeWidgetItem* r) {
        if (r->text(ColFolder) == folder)
            return;
        r->setText(ColFolder, folder);
        r->setToolTip(ColFolder, folder);
    };
    setFolder(row);
    const int pkgPrio = int(p.value(QStringLiteral("priority")).toInteger());
    gui::setHosterPriorityCell(row, ColPriority, pkgPrio, pkgPrio);
    for (int i = 0; i < row->childCount(); ++i) {
        setFolder(row->child(i));
        setLinkPriority(row->child(i), m_links.value(row->child(i)->data(ColName, kLinkIdRole).toLongLong()));
    }
    row->setText(ColName, QStringLiteral("%1 (%2)").arg(argStr(p.value(QStringLiteral("name")).toString()), argStr(row->childCount())));
    const QStringList pw = p.value(QStringLiteral("passwords")).toVariant().toStringList();
    QStringList tip;
    if (!pw.isEmpty())
        tip << tr("Archive passwords: %1").arg(pw.join(QStringLiteral(", ")));
    if (!folder.isEmpty())
        tip << tr("Download to: %1").arg(folder);
    row->setToolTip(ColName, tip.join(QLatin1Char('\n')));
    row->setText(ColSize, size > 0 ? formatByteSize(size) : QString());
    row->setData(ColSize, Qt::UserRole, size);
    row->setText(ColHoster, hosts.join(QStringLiteral(", ")));
    row->setData(ColHoster, kHostsRole, hosts);
    QString status = tr("%1 online").arg(online);
    if (offline > 0)
        status += QStringLiteral(", ") + tr("%1 offline").arg(offline);
    if (checking > 0)
        status += QStringLiteral(", ") + tr("%1 checking").arg(checking);
    row->setText(ColStatus, status);
    // big packages start collapsed (uistate.yml grabberExpandMaxLinks)
    const bool expand = m_userExpanded.value(id, row->childCount() <= theUiState.grabberExpandMaxLinks());
    if (row->isExpanded() != expand)
        row->setExpanded(expand);
    m_filling = was;
}

void LinkGrabberPanel::fillLink(QTreeWidgetItem* row, const QCborMap& k)
{
    const bool was = m_filling;
    m_filling = true;
    const QString url = k.value(QStringLiteral("url")).toString();
    QString name = k.value(QStringLiteral("name")).toString();
    if (name.isEmpty())
        name = QUrl(url).fileName().isEmpty() ? url : QUrl(url).fileName();
    row->setText(ColName, name);
    row->setIcon(ColName, fileTypeIconForName(name));
    row->setFlags(row->flags() | Qt::ItemIsUserCheckable);
    const bool enabled = k.value(QStringLiteral("enabled")).toBool();
    row->setCheckState(ColName, enabled ? Qt::Checked : Qt::Unchecked);
    const qint64 size = k.value(QStringLiteral("size")).toInteger();
    row->setText(ColSize, size > 0 ? formatByteSize(size) : QString());
    row->setData(ColSize, Qt::UserRole, size);
    const QString host = k.value(QStringLiteral("host")).toString();
    row->setText(ColHoster, host);
    row->setData(ColHoster, kHostsRole, host.isEmpty() ? QStringList() : QStringList{host});
    const int status = int(k.value(QStringLiteral("status")).toInteger());
    QString text;
    switch (status) {
    case gui::LinkChecking: text = tr("Checking..."); break;
    case gui::LinkOnline: text = tr("Online"); break;
    case gui::LinkOffline: text = tr("Offline"); break;
    default: text = tr("Unknown"); break;
    }
    if (k.value(QStringLiteral("dupe")).toBool())
        text = tr("Already in downloads");
    row->setText(ColStatus, text);
    row->setIcon(ColStatus, gui::linkStatusIcon(status));
    row->setText(ColSource, url);
    row->setToolTip(ColSource, url);
    const QCborArray variants = k.value(QStringLiteral("variants")).toArray();
    const qint64 variant = k.value(QStringLiteral("variant")).toInteger(-1);
    row->setText(ColQuality, variant >= 0 && variant < variants.size()
                                 ? variants.at(variant).toMap().value(QStringLiteral("name")).toString()
                                 : QString());
    setLinkPriority(row, k);
    // disabled, offline or a dupe: greyed, they are not started
    const bool grey = !enabled || status == gui::LinkOffline || k.value(QStringLiteral("dupe")).toBool();
    const QVariant fg = grey ? QVariant(palette().brush(QPalette::Disabled, QPalette::Text)) : QVariant();
    for (int c = 0; c < ColCount; ++c)
        row->setData(c, Qt::ForegroundRole, fg);
    m_filling = was;
}

void LinkGrabberPanel::setCrawling(int n)
{
    m_crawling = n;
    int online = 0;
    for (const QCborMap& k : std::as_const(m_links))
        online += k.value(QStringLiteral("status")).toInteger() == gui::LinkOnline ? 1 : 0;
    QString text = tr("%n link(s) in %1 package(s)", nullptr, int(m_links.size())).arg(m_packages.size());
    if (!m_links.isEmpty())
        text += QStringLiteral(", ") + tr("%1 online").arg(online);
    if (n > 0)
        text += QStringLiteral(" — ") + tr("crawling %n link(s)...", nullptr, n);
    m_statusLabel->setText(text);
    updateActions();
    emit countChanged(int(m_packages.size()), n);
}

void LinkGrabberPanel::createSidebar()
{
    auto* bar = m_sidebar = new ActionSidebar(QStringLiteral("hoster"), this);
    bar->add("ListAdd.ico", tr("Add Links..."), this, [this] { promptAddLinks(); })
        ->setToolTip(tr("Links to crawl into the list, one per line"));
    bar->addSeparator();
    m_startAction = bar->add("Start.ico", tr("Start All"), this, [this] { confirm(m_packageRows.keys(), {}); });
    m_startAction->setToolTip(tr("Every enabled link that is not offline starts downloading"));
    m_stopAction = bar->add("Stop.ico", tr("Stop Crawling"), this,
                            [this] { send(IpcMessage(IpcMsgType::AbortGrabberCrawls)); });
    m_removeAction = bar->add("ListRemove.ico", tr("Remove"), this, &LinkGrabberPanel::removeSelection);
    m_clearAction = bar->add("DeleteAll.ico", tr("Clear"), this, &LinkGrabberPanel::clearAll);
    m_clearAction->setToolTip(tr("Removes every link and stops the crawling"));
    bar->addSeparator();
    m_folderAction = bar->add("Folders.ico", tr("Download to..."), this, &LinkGrabberPanel::setDownloadDir);
    m_recheckAction = bar->add("Restore.ico", tr("Check Again"), this, &LinkGrabberPanel::recheckSelection);
    m_copyAction = bar->add("Copy.ico", tr("Copy Links"), this, &LinkGrabberPanel::copyLinks);
    m_browserAction = bar->add("Web.ico", tr("Open in Browser"), this, &LinkGrabberPanel::openInBrowser);
}

void LinkGrabberPanel::updateActions()
{
    m_startAction->setEnabled(!m_links.isEmpty());
    m_stopAction->setEnabled(m_crawling > 0);
    m_clearAction->setEnabled(!m_links.isEmpty() || m_crawling > 0);
    const bool any = !selectedLinkIds().isEmpty();
    for (QAction* a : {m_removeAction, m_recheckAction, m_copyAction, m_browserAction})
        a->setEnabled(any);
    m_folderAction->setEnabled(!touchedPackageIds().isEmpty());
}

void LinkGrabberPanel::clearAll()
{
    if (m_links.isEmpty() && m_crawling == 0)
        return;
    if (QMessageBox::question(this, tr("Clear"), tr("Remove every link from the Link Grabber?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        == QMessageBox::Yes)
        cleanup(QStringLiteral("all"));
}

void LinkGrabberPanel::recheckSelection()
{
    IpcMessage req(IpcMsgType::RecheckGrabberLinks);
    req.append(toCbor(selectedLinkIds()));
    req.append(QCborArray{});
    send(std::move(req));
}

void LinkGrabberPanel::showContextMenu(const QPoint& pos)
{
    const QList<qint64> links = selectedLinkIds();
    const QList<qint64> pkgs = touchedPackageIds();
    QMenu menu(this);
    QAction* start = menu.addAction(menuIcon("Start.ico"), tr("Start Downloads"));
    menu.setDefaultAction(start);
    menu.addSeparator();
    QAction* rename = menu.addAction(menuIcon("Rename.ico"), tr("Rename Package..."));
    QAction* password = menu.addAction(menuIcon("Security.ico"), tr("Set Passwords..."));
    QAction* folder = menu.addAction(menuIcon("Folders.ico"), tr("Download to..."));
    // several packages: merged under a name picked from theirs (or a new one)
    QAction* merge = menu.addAction(menuIcon("ListAdd.ico"),
                                    pkgs.size() > 1 ? tr("Merge Packages...") : tr("Merge into New Package..."));
    QAction* split = menu.addAction(menuIcon("SplitWindow.ico"), tr("Split by Hoster"));
    menu.addSeparator();
    QAction* enable = menu.addAction(tr("Enable"));
    QAction* disable = menu.addAction(tr("Disable"));
    QAction* recheck = menu.addAction(menuIcon("Restore.ico"), tr("Check Again"));
    // the media link under the cursor (else the first selected one): its qualities
    qint64 mediaLink = 0;
    if (const QTreeWidgetItem* at = m_tree->itemAt(pos))
        mediaLink = at->data(ColName, kLinkIdRole).toLongLong();
    if (m_links.value(mediaLink).value(QStringLiteral("variants")).toArray().isEmpty())
        mediaLink = 0;
    for (const qint64 id : links)
        if (mediaLink == 0 && !m_links.value(id).value(QStringLiteral("variants")).toArray().isEmpty())
            mediaLink = id;
    if (mediaLink != 0)
        addQualityMenu(menu.addMenu(tr("Quality")), mediaLink);
    // JD's priority: a package row sets the package's (its links at Default follow), a link row its own
    QList<qint64> prioPackages;
    QList<qint64> prioLinks;
    QSet<int> prioNow;
    gui::HosterFindNow findNow;
    for (const QTreeWidgetItem* r : m_tree->selectedItems()) {
        if (const qint64 pkg = r->data(ColName, kPackageIdRole).toLongLong(); pkg != 0 && m_packages.contains(pkg)) {
            prioPackages << pkg;
            prioNow << int(m_packages.value(pkg).value(QStringLiteral("priority")).toInteger());
            findNow.add(int(m_packages.value(pkg).value(QStringLiteral("find")).toInteger()), 0);
        } else if (const qint64 link = r->data(ColName, kLinkIdRole).toLongLong(); link != 0 && m_links.contains(link)) {
            prioLinks << link;
            const QCborMap k = m_links.value(link);
            prioNow << int(k.value(QStringLiteral("priority")).toInteger());
            findNow.add(int(k.value(QStringLiteral("find")).toInteger()),
                        int(m_packages.value(k.value(QStringLiteral("packageId")).toInteger()).value(QStringLiteral("find")).toInteger()));
        }
    }
    QActionGroup* prioGroup = gui::addHosterPriorityMenu(menu, prioNow, !prioPackages.isEmpty() || !prioLinks.isEmpty());
    // its own "Find links on ed3k": "Show more controls" only
    QActionGroup* findGroup = thePrefs.showExtControls()
        ? gui::addHosterFindMenu(menu, findNow, m_findCheck->isChecked(), !prioPackages.isEmpty() || !prioLinks.isEmpty()) : nullptr;
    menu.addSeparator();
    QAction* remove = menu.addAction(menuIcon("ListRemove.ico"), tr("Remove"));
    QMenu* cleanMenu = menu.addMenu(menuIcon("DeleteSelected.ico"), tr("Remove from List"));
    QAction* offline = cleanMenu->addAction(tr("Offline Links"));
    QAction* disabled = cleanMenu->addAction(tr("Disabled Links"));
    QAction* dupes = cleanMenu->addAction(tr("Links Already in Downloads"));
    menu.addSeparator();
    QAction* copy = menu.addAction(menuIcon("Copy.ico"), tr("Copy Links"));
    QAction* browser = menu.addAction(menuIcon("Web.ico"), tr("Open in Browser"));
    menu.addSeparator();
    QAction* add = menu.addAction(menuIcon("ListAdd.ico"), tr("Add Links..."));
    QAction* stop = nullptr;
    if (m_crawling > 0)
        stop = menu.addAction(menuIcon("Stop.ico"), tr("Stop Crawling"));
    m_sidebar->addShowAction(&menu);
    for (QAction* a : {start, enable, disable, recheck, remove, copy, browser, merge})
        a->setEnabled(!links.isEmpty());
    rename->setEnabled(pkgs.size() == 1);
    password->setEnabled(!pkgs.isEmpty());
    folder->setEnabled(!pkgs.isEmpty());
    split->setEnabled(!pkgs.isEmpty());

    QAction* chosen = menu.exec(m_tree->viewport()->mapToGlobal(pos));
    if (!chosen)
        return;
    if (chosen->actionGroup() == prioGroup || (findGroup && chosen->actionGroup() == findGroup)) {
        IpcMessage req(chosen->actionGroup() == prioGroup ? IpcMsgType::SetGrabberPriority : IpcMsgType::SetGrabberFind);
        req.append(toCbor(prioPackages));
        req.append(toCbor(prioLinks));
        req.append(qint64(chosen->data().toInt()));
        send(std::move(req));
    } else if (chosen == start) {
        confirm(selectedPackageIds(), links);
    } else if (chosen == rename) {
        renamePackage();
    } else if (chosen == password) {
        setPasswords();
    } else if (chosen == folder) {
        setDownloadDir();
    } else if (chosen == merge) {
        mergeSelection();
    } else if (chosen == split) {
        IpcMessage req(IpcMsgType::MoveGrabberLinks);
        req.append(QCborArray{});
        req.append(qint64(0));
        req.append(QString());
        req.append(toCbor(pkgs));
        send(std::move(req));
    } else if (chosen == enable || chosen == disable) {
        IpcMessage req(IpcMsgType::SetGrabberLinksEnabled);
        req.append(toCbor(links));
        req.append(chosen == enable);
        send(std::move(req));
    } else if (chosen == recheck) {
        recheckSelection();
    } else if (chosen == remove) {
        removeSelection();
    } else if (chosen == offline) {
        cleanup(QStringLiteral("offline"));
    } else if (chosen == disabled) {
        cleanup(QStringLiteral("disabled"));
    } else if (chosen == dupes) {
        cleanup(QStringLiteral("dupes"));
    } else if (chosen == copy) {
        copyLinks();
    } else if (chosen == browser) {
        openInBrowser();
    } else if (chosen == add) {
        promptAddLinks();
    } else if (chosen == stop) {
        send(IpcMessage(IpcMsgType::AbortGrabberCrawls));
    }
}

void LinkGrabberPanel::onItemChanged(QTreeWidgetItem* row, int column)
{
    if (m_filling || column != ColName)
        return;
    const qint64 id = row->data(ColName, kLinkIdRole).toLongLong();
    if (id == 0)
        return;
    const bool on = row->checkState(ColName) == Qt::Checked;
    if (on == m_links.value(id).value(QStringLiteral("enabled")).toBool())
        return;
    // the selection follows a click on a selected row (a whole block at once)
    QList<qint64> ids{id};
    if (row->isSelected())
        ids = selectedLinkIds();
    IpcMessage req(IpcMsgType::SetGrabberLinksEnabled);
    req.append(toCbor(ids));
    req.append(on);
    send(std::move(req));
}

QList<qint64> LinkGrabberPanel::selectedLinkIds() const
{
    QList<qint64> out;
    QSet<qint64> seen;   // a long selection: no search of the list per row
    const auto take = [&out, &seen](const QTreeWidgetItem* row) {
        if (const qint64 id = row->data(ColName, kLinkIdRole).toLongLong(); id != 0 && !seen.contains(id)) {
            seen.insert(id);
            out << id;
        }
    };
    for (QTreeWidgetItem* row : m_tree->selectedItems()) {
        take(row);
        for (int i = 0; i < row->childCount(); ++i)
            take(row->child(i));
    }
    return out;
}

QList<qint64> LinkGrabberPanel::selectedPackageIds() const
{
    QList<qint64> out;
    for (QTreeWidgetItem* row : m_tree->selectedItems())
        if (const qint64 id = row->data(ColName, kPackageIdRole).toLongLong(); id != 0)
            out << id;
    return out;
}

QList<qint64> LinkGrabberPanel::touchedPackageIds() const
{
    QList<qint64> out;
    QSet<qint64> seen;
    for (QTreeWidgetItem* row : m_tree->selectedItems()) {
        const QTreeWidgetItem* pkg = row->parent() ? row->parent() : row;
        if (const qint64 id = pkg->data(ColName, kPackageIdRole).toLongLong(); id != 0 && !seen.contains(id)) {
            seen.insert(id);
            out << id;
        }
    }
    return out;
}

void LinkGrabberPanel::confirm(const QList<qint64>& packageIds, const QList<qint64>& linkIds)
{
    if (!m_ipc || (packageIds.isEmpty() && linkIds.isEmpty()))
        return;
    IpcMessage req(IpcMsgType::ConfirmGrabberLinks);
    req.append(toCbor(packageIds));
    req.append(toCbor(linkIds));
    req.append(false);   // offline links stay
    QPointer<LinkGrabberPanel> self(this);
    m_ipc->sendRequest(std::move(req), [self](const IpcMessage& r) {
        if (!self || !r.isValid())
            return;
        const QCborMap res = r.fieldMap(1);
        if (!r.fieldBool(0))
            AsyncMessageBox::warning(self, tr("Link Grabber"), res.value(QStringLiteral("error")).toString());
        else if (const int kept = int(res.value(QStringLiteral("kept")).toInteger()); kept > 0)
            AsyncMessageBox::warning(self, tr("Link Grabber"),
                                 tr("%n link(s) not started: the hoster download list is full. Remove finished "
                                    "downloads, or raise ed3k: hoster: maxItems in preferences.yml.",
                                    nullptr, kept));
        else if (res.value(QStringLiteral("ids")).toArray().isEmpty())
            AsyncMessageBox::information(self, tr("Link Grabber"),
                                     tr("Nothing to start: the links are disabled, offline or downloading already."));
    });
}

void LinkGrabberPanel::renamePackage()
{
    const QList<qint64> pkgs = touchedPackageIds();
    if (pkgs.size() != 1)
        return;
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Rename Package"), tr("Package name:"), QLineEdit::Normal,
                                               m_packages.value(pkgs.first()).value(QStringLiteral("name")).toString(), &ok)
                             .trimmed();
    if (!ok || name.isEmpty())
        return;
    IpcMessage req(IpcMsgType::EditGrabberPackages);
    req.append(toCbor(pkgs));
    req.append(name);
    send(std::move(req));
}

void LinkGrabberPanel::setPasswords()
{
    const QList<qint64> pkgs = touchedPackageIds();
    if (pkgs.isEmpty())
        return;
    const QStringList now = m_packages.value(pkgs.first()).value(QStringLiteral("passwords")).toVariant().toStringList();
    bool ok = false;
    const QString text = QInputDialog::getMultiLineText(
        this, tr("Set Passwords"),
        tr("Archive passwords for %n package(s), one per line; extraction tries them:", nullptr, int(pkgs.size())),
        now.join(QLatin1Char('\n')), &ok);
    if (!ok)
        return;
    IpcMessage req(IpcMsgType::EditGrabberPackages);
    req.append(toCbor(pkgs));
    req.append(QString());
    req.append(QCborArray::fromStringList(lines(text)));
    send(std::move(req));
}

void LinkGrabberPanel::setDownloadDir()
{
    const QList<qint64> touched = touchedPackageIds();
    if (touched.isEmpty())
        return;
    // taken before the dialog: pushes change the selection meanwhile
    const QList<qint64> pkgs = selectedPackageIds();
    const QList<qint64> links = selectedLinkIds();
    const QString now = m_packages.value(touched.first()).value(QStringLiteral("destDir")).toString();
    const QString dir = QDir::fromNativeSeparators(
        FolderPickerDialog::getExistingDirectory(
            this, m_ipc, QStringLiteral("grabberDownloadTo"), tr("Download to"), now, thePrefs.incomingDir())
            .trimmed());
    if (dir.isEmpty())
        return;
    IpcMessage req(IpcMsgType::EditGrabberPackages);
    req.append(toCbor(pkgs));
    req.append(QString());
    req.append(QCborValue(nullptr));   // passwords kept
    req.append(dir);
    req.append(toCbor(links));
    send(std::move(req));
}

void LinkGrabberPanel::mergeSelection()
{
    const QList<qint64> links = selectedLinkIds();
    if (links.isEmpty())
        return;
    const QList<qint64> pkgs = touchedPackageIds();
    QStringList names;
    for (const qint64 id : pkgs)
        if (const QString n = m_packages.value(id).value(QStringLiteral("name")).toString(); !n.isEmpty() && !names.contains(n))
            names << n;
    if (names.isEmpty())
        names << QString();
    bool ok = false;
    const QString name = QInputDialog::getItem(this, pkgs.size() > 1 ? tr("Merge Packages") : tr("Merge into New Package"),
                                               tr("Package name:"), names, 0, true, &ok)
                             .trimmed();
    if (!ok || name.isEmpty())
        return;
    IpcMessage req(IpcMsgType::MoveGrabberLinks);
    req.append(toCbor(links));
    req.append(qint64(0));
    req.append(name);
    send(std::move(req));
}

void LinkGrabberPanel::removeSelection()
{
    const QList<qint64> links = selectedLinkIds();
    const QList<qint64> pkgs = selectedPackageIds();
    if (links.isEmpty() && pkgs.isEmpty())
        return;
    IpcMessage req(IpcMsgType::RemoveGrabberLinks);
    req.append(toCbor(links));
    req.append(toCbor(pkgs));
    req.append(QString());
    send(std::move(req));
}

void LinkGrabberPanel::cleanup(const QString& mode)
{
    IpcMessage req(IpcMsgType::RemoveGrabberLinks);
    req.append(QCborArray{});
    req.append(QCborArray{});
    req.append(mode);
    send(std::move(req));
}

void LinkGrabberPanel::copyLinks()
{
    QStringList urls;
    for (const qint64 id : selectedLinkIds())
        urls << m_links.value(id).value(QStringLiteral("url")).toString();
    if (!urls.isEmpty())
        Clipboard::setText(urls.join(QLatin1Char('\n')));
}

void LinkGrabberPanel::openInBrowser()
{
    const QList<qint64> links = selectedLinkIds();
    if (links.size() > kOpenWithoutAsking
        && QMessageBox::question(this, tr("Open in Browser"), tr("Open %n links in the browser?", nullptr, int(links.size())))
               != QMessageBox::Yes)
        return;
    for (const qint64 id : links)
        QDesktopServices::openUrl(QUrl(m_links.value(id).value(QStringLiteral("url")).toString()));
}

void LinkGrabberPanel::send(IpcMessage req)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    QPointer<LinkGrabberPanel> self(this);
    m_ipc->sendRequest(std::move(req), [self](const IpcMessage& r) {
        if (self && r.isValid() && !r.fieldBool(0))
            AsyncMessageBox::warning(self, tr("Link Grabber"), r.fieldMap(1).value(QStringLiteral("error")).toString());
    });
}

IpcMessage LinkGrabberPanel::grabRequest(const QString& text, const QString& source, bool deep,
                                         const QString& package, const QStringList& passwords, bool clipboard,
                                         bool paused, const QString& destDir, bool remember)
{
    IpcMessage req(IpcMsgType::GrabLinks);
    req.append(text);
    req.append(source);
    req.append(deep);
    req.append(package.trimmed());
    req.append(QCborArray::fromStringList(passwords));
    req.append(false);   // into the list
    req.append(clipboard);
    req.append(paused);
    req.append(destDir);   // empty: the remembered one
    req.append(remember);
    return req;
}

void LinkGrabberPanel::addQualityMenu(QMenu* menu, qint64 linkId)
{
    const QCborMap k = m_links.value(linkId);
    const QCborArray variants = k.value(QStringLiteral("variants")).toArray();
    const qint64 current = k.value(QStringLiteral("variant")).toInteger(-1);
    for (qsizetype i = 0; i < variants.size(); ++i) {
        const QString name = variants.at(i).toMap().value(QStringLiteral("name")).toString();
        QAction* a = menu->addAction(name);
        a->setCheckable(true);
        a->setChecked(i == current);
        // the selected links that have it switch too; the link itself always
        connect(a, &QAction::triggered, this, [this, linkId, name] {
            QList<qint64> ids = selectedLinkIds();
            if (!ids.contains(linkId))
                ids = {linkId};
            IpcMessage req(IpcMsgType::SetGrabberLinkVariant);
            req.append(toCbor(ids));
            req.append(name);
            send(std::move(req));
        });
    }
}

void LinkGrabberPanel::setLinkPriority(QTreeWidgetItem* row, const QCborMap& k) const
{
    const int own = int(k.value(QStringLiteral("priority")).toInteger());
    const int pkg = int(m_packages.value(k.value(QStringLiteral("packageId")).toInteger())
                            .value(QStringLiteral("priority")).toInteger());
    gui::setHosterPriorityCell(row, ColPriority, own, own != 0 ? own : pkg,
                               own == 0 && pkg != 0 ? gui::hosterPriorityFollowsTip(pkg) : QString());
}

} // namespace eMule
