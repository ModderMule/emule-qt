#include "pch.h"
/// @file Ed3kOwnSetsView.cpp
/// @brief "My ed3k Folders" — implementation.

#include "panels/Ed3kOwnSetsView.h"
#include "dialogs/Ed3kSetsDialog.h"

#include "app/IpcClient.h"
#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "dialogs/Ed3kSellDialogs.h"
#include "dialogs/Ed3kSetAuthorDialogs.h"
#include "utils/AsyncMessageBox.h"
#include "utils/MenuUtils.h"
#include "utils/StringUtils.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QApplication>
#include <QCborMap>
#include <QClipboard>
#include <QHeaderView>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QDir>
#include <QFileDialog>
#include <QSaveFile>
#include <QStandardPaths>

#include "utils/Ed3kFolderFile.h"

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Col { ColTitle, ColFiles, ColSize, ColVersion, ColKind, ColSale };
constexpr int kIdRole = Qt::UserRole;

QString kindText(qint64 kind)
{
    switch (kind) {
    case 2:
        return Ed3kOwnSetsView::tr("Hidden");
    case 3:
        return Ed3kOwnSetsView::tr("Paid");
    case 4:
        return Ed3kOwnSetsView::tr("Part");
    default:
        return Ed3kOwnSetsView::tr("Open");
    }
}

} // namespace

Ed3kOwnSetsView::Ed3kOwnSetsView(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* list = new ListTreeWidget;
    m_list = list;
    m_list->setHeaderLabels({tr("Title"), tr("Files"), tr("Size"), tr("Version"), tr("Kind"), tr("Sale")});
    m_list->setRootIsDecorated(false);
    m_list->setAlternatingRowColors(true);
    m_list->setSortingEnabled(true);
    m_list->sortByColumn(ColTitle, Qt::AscendingOrder);
    list->bindColumns(QStringLiteral("ed3kOwnSets"), {260, 60, 90, 90, 80, 110});
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QTreeWidget::customContextMenuRequested, this, &Ed3kOwnSetsView::onContextMenu);
    layout->addWidget(m_list);
}

void Ed3kOwnSetsView::setIpcClient(IpcClient* ipc)
{
    if (m_ipc)
        disconnect(m_ipc, nullptr, this, nullptr);
    m_ipc = ipc;
    if (!m_ipc)
        return;
    connect(m_ipc, &IpcClient::ed3kOwnSetsChanged, this, [this](const IpcMessage& msg) {
        showRows(msg.fieldMap(0).value(QStringLiteral("sets")).toArray());
    });
    connect(m_ipc, &IpcClient::connected, this, &Ed3kOwnSetsView::refresh);
}

void Ed3kOwnSetsView::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->requestEd3kOwnSets([self = QPointer(this)](const IpcMessage& r) {
        if (self && r.fieldBool(0))
            self->showRows(r.fieldMap(1).value(QStringLiteral("sets")).toArray());
    });
}

void Ed3kOwnSetsView::choosePublishNewVersion(QWidget* parent)
{
    QStringList titles;
    QStringList ids;
    for (const auto& v : m_rows) {
        const QCborMap m = v.toMap();
        // a paid set not sold yet has no version to follow
        if (m.value(QStringLiteral("kind")).toInteger() == 3 && m.value(QStringLiteral("scope")).toString().isEmpty())
            continue;
        // a fixed one keeps its version
        if (m.value(QStringLiteral("fixed")).toBool())
            continue;
        titles << m.value(QStringLiteral("title")).toString();
        ids << m.value(QStringLiteral("id")).toString();
    }
    if (ids.isEmpty()) {
        AsyncMessageBox::information(parent, tr("Publish New Version"), tr("You have no updatable ed3k folders yet. Create one first."));
        return;
    }
    bool ok = false;
    const QString title = QInputDialog::getItem(parent, tr("Publish New Version"), tr("ed3k folder:"), titles, 0, false, &ok);
    if (ok)
        control(1, ids.value(titles.indexOf(title)));
}

void Ed3kOwnSetsView::addSetActions(QMenu* menu, const QString& id)
{
    const QCborMap row = rowOf(id);
    const bool have = !row.isEmpty();
    const bool paid = row.value(QStringLiteral("kind")).toInteger() == 3;
    const bool sold = !row.value(QStringLiteral("scope")).toString().isEmpty();
    const bool stopped = row.value(QStringLiteral("stopped")).toBool();
    const bool published = row.value(QStringLiteral("published")).toBool();
    // one version for good: no new one, no other name, no guests
    const bool fixed = row.value(QStringLiteral("fixed")).toBool();
    const bool open = row.value(QStringLiteral("kind")).toInteger() == 1;

    // its link names the version: there is none before it is published
    menu->addAction(menuIcon("eD2kLink.ico"), tr("Copy Link"), this, [this, id] { copyLink(id); })
        ->setEnabled(have && (!paid || sold) && (!fixed || row.value(QStringLiteral("seq")).toInteger() > 0));
    menu->addAction(menuIcon("FolderOpen.ico"), tr("Save .ed3kset File..."), this, [this, id] { saveFile(id); })
        ->setEnabled(open && row.value(QStringLiteral("seq")).toInteger() > 0);
    menu->addSeparator();
    if (fixed)   // the same version: a file put back, or after Unpublish
        menu->addAction(tr("Publish Again"), this, [this, id] { control(1, id); });
    else
        menu->addAction(tr("Publish New Version"), this, [this, id] { control(1, id); })->setEnabled(have && (!paid || sold));
    menu->addAction(tr("Rename..."), this, [this, id] { rename(id); })->setEnabled(have && !fixed);
    menu->addAction(tr("File Types for Followers..."), this, [this, id] { editExts(id); })->setEnabled(have && !fixed);
    if constexpr (kEd3kSellingShown) {
        menu->addSeparator();
        // a hidden set is not sold (paid hidden sets are not offered)
        const bool sellable = have && row.value(QStringLiteral("kind")).toInteger() != 2;
        menu->addAction(sold ? tr("Change Terms...") : tr("Sell..."), this, [this, id] { sell(id); })->setEnabled(sellable);
        menu->addAction(stopped ? tr("Resume Selling") : tr("Stop Selling"), this, [this, id] { stopOrResume(id); })->setEnabled(sold);
    }
    // hops.md §1: refused for files under the other key: the set may go there
    const QString offerKey = row.value(QStringLiteral("offerKey")).toString();
    if (!offerKey.isEmpty())
        menu->addAction(offerKey == QLatin1String("Anonymous") ? tr("Share Under Anonymous Key...") : tr("Share Under Node Key..."),
                        this, [this, id, offerKey] { shareUnderKey(id, offerKey); });
    // multi-author-set.md: rules of parts, co-owners, handed folders; a part: its certificate
    const qint64 kind = row.value(QStringLiteral("kind")).toInteger();
    const bool coOwned = row.value(QStringLiteral("coOwned")).toBool();
    menu->addSeparator();
    if (kind == 4) {
        menu->addAction(tr("Certificate..."), this, [this, id] { editPartCert(id); });
        menu->addAction(tr("Copy Author Key"), this, [row] {
            QApplication::clipboard()->setText(row.value(QStringLiteral("authorKey")).toString());
        });
    } else if (have) {
        menu->addAction(tr("Visitor Parts..."), this, [this, id] { editOpenRules(id); })->setEnabled(kind != 2 && !coOwned && !fixed);
        menu->addAction(tr("Co-owners..."), this, [this, id] { editCoOwners(id); })->setEnabled(kind == 1 && !coOwned && !fixed);
        menu->addAction(tr("Hand Over Folder..."), this, [this, id] { handOverFolder(id); })->setEnabled(kind != 2 && !coOwned && !fixed);
        const QCborArray mounts = row.value(QStringLiteral("mounts")).toArray();
        if (!mounts.isEmpty()) {
            QMenu* back = menu->addMenu(tr("Take Back Folder"));
            for (const auto& v : mounts) {
                const QString path = v.toMap().value(QStringLiteral("path")).toString();
                back->addAction(path, this, [this, id, path] { takeBackFolder(id, path); });
            }
        }
    }
    menu->addSeparator();
    menu->addAction(menuIcon("Delete.ico"), tr("Unpublish..."), this, [this, id] { unpublish(id); })->setEnabled(have && published);
}

void Ed3kOwnSetsView::addPanelActions(QMenu* menu, QWidget* parent)
{
    const bool up = m_ipc && m_ipc->isConnected();
    menu->addSeparator();
    menu->addAction(tr("Issue Certificate..."), this, [this, parent] { issueCert(parent); })->setEnabled(up);
    menu->addAction(tr("Join as Co-owner..."), this, [this, parent] { joinCoOwner(parent); })->setEnabled(up);
    menu->addAction(tr("My Author Keys..."), this, [this, parent] { showAuthorKeys(parent); })->setEnabled(up);
}

void Ed3kOwnSetsView::showRows(const QCborArray& sets)
{
    m_rows = sets;
    const QString current = m_list->currentItem() ? m_list->currentItem()->data(ColTitle, kIdRole).toString() : QString();
    m_list->setSortingEnabled(false);
    m_list->clear();
    for (const auto& v : sets) {
        const QCborMap m = v.toMap();
        auto* item = new SortableTreeItem;
        const QString id = m.value(QStringLiteral("id")).toString();
        item->setData(ColTitle, kIdRole, id);
        item->setText(ColTitle, m.value(QStringLiteral("title")).toString());
        const QString error = m.value(QStringLiteral("error")).toString();
        if (!error.isEmpty())
            item->setToolTip(ColTitle, error);
        const qint64 files = m.value(QStringLiteral("files")).toInteger();
        item->setText(ColFiles, QString::number(files));
        item->setData(ColFiles, SortRole, files);
        item->setTextAlignment(ColFiles, Qt::AlignRight | Qt::AlignVCenter);
        const qint64 size = m.value(QStringLiteral("size")).toInteger();
        item->setText(ColSize, formatByteSize(size));
        item->setData(ColSize, SortRole, size);
        item->setTextAlignment(ColSize, Qt::AlignRight | Qt::AlignVCenter);
        const qint64 seq = m.value(QStringLiteral("seq")).toInteger();
        QString version = seq > 0 ? QString::number(seq) : tr("none");
        if (m.value(QStringLiteral("building")).toBool())
            version = tr("publishing...");
        else if (seq > 0 && !m.value(QStringLiteral("published")).toBool())
            version = tr("%1 (unpublished)").arg(seq);
        else if (!error.isEmpty())
            version = tr("%1 (failed)").arg(seq);
        if (seq > 0 && m.value(QStringLiteral("fixed")).toBool() && version == QString::number(seq))
            version = tr("fixed");
        item->setText(ColVersion, version);
        item->setData(ColVersion, SortRole, seq);
        const qint64 kind = m.value(QStringLiteral("kind")).toInteger();
        // hops.md §1: the user sees which key a set is under
        const bool anon = m.value(QStringLiteral("key")).toString() == QLatin1String("Anonymous");
        QString kindLabel = kindText(kind);
        // multi-author-set.md §1: co-owned (another's set, or one with co-owners)
        if (m.value(QStringLiteral("coOwned")).toBool())
            kindLabel = tr("%1 (co-owner)").arg(kindLabel);
        else if (m.value(QStringLiteral("coOwners")).toArray().size() > 1)
            kindLabel = tr("%1 (shared)").arg(kindLabel);
        item->setText(ColKind, anon ? tr("%1 (anonymous)").arg(kindLabel) : kindLabel);
        if (kind == 4)
            item->setToolTip(ColKind, m.value(QStringLiteral("partOf")).toString());
        if (kind == 3) {
            const bool hasScope = !m.value(QStringLiteral("scope")).toString().isEmpty();
            item->setText(ColSale, !hasScope                                     ? tr("Not sold")
                                   : m.value(QStringLiteral("stopped")).toBool() ? tr("Stopped")
                                                                                 : tr("Sold"));
        }
        m_list->addTopLevelItem(item);
        if (id == current)
            m_list->setCurrentItem(item);
        // a refusal offering another key: asked once
        const QString offerKey = m.value(QStringLiteral("offerKey")).toString();
        if (!offerKey.isEmpty() && !m_keyAsked.contains(id + QLatin1Char('/') + offerKey)) {
            m_keyAsked.insert(id + QLatin1Char('/') + offerKey);
            QTimer::singleShot(0, this, [this, id, offerKey] { shareUnderKey(id, offerKey); });
        }
    }
    m_list->setSortingEnabled(true);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kOwnSetsView::onContextMenu(const QPoint& pos)
{
    const QTreeWidgetItem* item = m_list->itemAt(pos);
    const QString id = item ? item->data(ColTitle, kIdRole).toString() : QString();
    QMenu menu(this);
    addSetActions(&menu, id);
    menu.exec(m_list->viewport()->mapToGlobal(pos));
}

QCborMap Ed3kOwnSetsView::rowOf(const QString& id) const
{
    if (id.isEmpty())
        return {};
    for (const auto& v : m_rows)
        if (v.toMap().value(QStringLiteral("id")).toString() == id)
            return v.toMap();
    return {};
}

void Ed3kOwnSetsView::control(int action, const QString& id, const QString& title)
{
    if (!m_ipc || id.isEmpty())
        return;
    m_ipc->controlEd3kOwnSet(action, id, title, [self = QPointer(this), action](const IpcMessage& r) {
        if (self && !r.fieldBool(0))
            self->showError(action == 2 ? tr("The folder was not unpublished.") : tr("No new version was published."), r);
    });
}

void Ed3kOwnSetsView::copyLink(const QString& id)
{
    if (!m_ipc)
        return;
    // a hidden set's link is a key: in the clipboard only, never logged
    m_ipc->requestEd3kOwnSetLink(id, [self = QPointer(this)](const IpcMessage& r) {
        if (!self)
            return;
        if (!r.fieldBool(0)) {
            self->showError(tr("The link is not available."), r);
            return;
        }
        QApplication::clipboard()->setText(r.fieldMap(1).value(QStringLiteral("link")).toString());
        if (r.fieldMap(1).value(QStringLiteral("hidden")).toBool())
            AsyncMessageBox::information(self, tr("Copy Link"),
                                         tr("The link of the hidden folder was copied. It is a key: whoever has it reads the "
                                            "folder. Give it only to the people who should."));
    });
}

void Ed3kOwnSetsView::saveFile(const QString& id)
{
    if (!m_ipc)
        return;
    m_ipc->requestEd3kOwnSetFile(id, [self = QPointer(this)](const IpcMessage& r) {
        if (!self)
            return;
        if (!r.fieldBool(0)) {
            self->showError(tr("The file is not available."), r);
            return;
        }
        const QCborMap m = r.fieldMap(1);
        // not inside the reply: the dialog runs its own event loop
        QTimer::singleShot(0, self, [self, m] {
            const QDir dir(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
            const QString path = QFileDialog::getSaveFileName(self, tr("Save ed3k Folder File"),
                                                              dir.filePath(m.value(QStringLiteral("name")).toString()),
                                                              gui::ed3kFolderFileFilter());
            if (path.isEmpty())
                return;
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly) || file.write(m.value(QStringLiteral("data")).toByteArray()) < 0 || !file.commit())
                AsyncMessageBox::warning(self, tr("Save ed3k Folder File"), tr("Cannot write %1: %2").arg(path, file.errorString()));
        });
    });
}

void Ed3kOwnSetsView::rename(const QString& id)
{
    const QCborMap row = rowOf(id);
    bool ok = false;
    const QString title = QInputDialog::getText(this, tr("Rename ed3k Folder"), tr("Title:"), QLineEdit::Normal,
                                                row.value(QStringLiteral("title")).toString(), &ok)
                              .trimmed();
    if (ok && !title.isEmpty())
        control(3, id, title);
}

void Ed3kOwnSetsView::editExts(const QString& id)
{
    if (!m_ipc)
        return;
    QStringList now;
    for (const auto& v : rowOf(id).value(QStringLiteral("exts")).toArray())
        now << v.toString();
    bool ok = false;
    // file-set.md §5.3: followers downloading by themselves take these by default
    const QString text = QInputDialog::getText(this, tr("File Types for Followers"),
                                               tr("Followers who download new files by themselves take these file "
                                                  "types by default (e.g. mkv mp3 jpg). Empty: no suggestion."),
                                               QLineEdit::Normal, Ed3kSetsDialog::extsText(now), &ok);
    if (!ok)
        return;
    m_ipc->setEd3kOwnSetExts(id, Ed3kSetsDialog::parseExts(text), [self = QPointer(this)](const IpcMessage& r) {
        if (self && !r.fieldBool(0))
            self->showError(tr("The file types were not set."), r);
    });
}

void Ed3kOwnSetsView::sell(const QString& id)
{
    if (!m_ipc)
        return;
    const QCborMap row = rowOf(id);
    const QString title = row.value(QStringLiteral("title")).toString();
    const QString scope = row.value(QStringLiteral("scope")).toString();
    // the defaults of a new offer (or the sale's terms), then the terms, then SellEd3k kind 2
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetEd3kSelling), [self = QPointer(this), id, title, scope](const IpcMessage& reply) {
        if (!self)
            return;
        // not inside the reply: the dialog runs its own event loop
        QTimer::singleShot(0, self, [self, r = reply, id, title, scope] {
            QCborMap terms = r.fieldBool(0) ? r.fieldMap(1).value(QStringLiteral("defaults")).toMap() : QCborMap{};
            if (!scope.isEmpty())
                for (const auto& v : r.fieldMap(1).value(QStringLiteral("sales")).toArray())
                    if (v.toMap().value(QStringLiteral("scope")).toString() == scope)
                        terms = v.toMap();
            const auto chosen = Ed3kSellTermsDialog::ask(self, scope.isEmpty() ? Ed3kSellTermsDialog::Mode::NewSet : Ed3kSellTermsDialog::Mode::Change,
                                                         terms, tr("Sell \"%1\"").arg(title));
            if (!chosen || !self || !self->m_ipc)
                return;
            IpcMessage req(IpcMsgType::SellEd3k);
            req.append(qint64(2));
            req.append(id);
            req.append(title);
            req.append(*chosen);
            self->m_ipc->sendRequest(std::move(req), [self](const IpcMessage& a) {
                if (!self)
                    return;
                if (!a.fieldBool(0)) {
                    self->showError(tr("The folder could not be sold."), a);
                    return;
                }
                self->refresh();
            });
        });
    });
}

void Ed3kOwnSetsView::stopOrResume(const QString& id)
{
    const QCborMap row = rowOf(id);
    const QString scope = row.value(QStringLiteral("scope")).toString();
    if (!m_ipc || scope.isEmpty())
        return;
    const bool stopped = row.value(QStringLiteral("stopped")).toBool();
    if (!stopped
        && QMessageBox::question(this, tr("Stop Selling"),
                                 tr("Stop selling \"%1\"?\n\nBuyers see it is no longer sold; passes held still work until they "
                                    "end. The files stay sealed.")
                                     .arg(row.value(QStringLiteral("title")).toString()))
               != QMessageBox::Yes)
        return;
    // §3 (#15): Ed3kSellControl 4 stop (an offer without price and shop), 5 sell again
    IpcMessage req(IpcMsgType::Ed3kSellControl);
    req.append(qint64(stopped ? 5 : 4));
    req.append(scope);
    req.append(QCborMap{});
    m_ipc->sendRequest(std::move(req), [self = QPointer(this), stopped](const IpcMessage& a) {
        if (self && !a.fieldBool(0))
            self->showError(stopped ? tr("It could not be sold again.") : tr("The sale could not be stopped."), a);
    });
}

void Ed3kOwnSetsView::unpublish(const QString& id)
{
    const QCborMap row = rowOf(id);
    if (QMessageBox::question(this, tr("Unpublish"),
                              tr("Stop publishing \"%1\"?\n\nIts files are no longer shared here; what the network holds of it "
                                 "runs out. \"%2\" brings it back.")
                                  .arg(row.value(QStringLiteral("title")).toString(),
                                       row.value(QStringLiteral("fixed")).toBool() ? tr("Publish Again") : tr("Publish New Version")),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    control(2, id);
}

void Ed3kOwnSetsView::shareUnderKey(const QString& id, const QString& key)
{
    const QCborMap row = rowOf(id);
    if (row.isEmpty() || !m_ipc)
        return;
    // hops.md §1: never moved unasked
    const QString text = row.value(QStringLiteral("error")).toString();
    if (QMessageBox::question(this, tr("My ed3k Folders"),
                              tr("\"%1\": %2").arg(row.value(QStringLiteral("title")).toString(), text),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_ipc->controlEd3kOwnSet(4, id, key, [self = QPointer(this)](const IpcMessage& r) {
        if (self && !r.fieldBool(0))
            self->showError(tr("The folder was not moved to the other key."), r);
    });
}

void Ed3kOwnSetsView::showError(const QString& what, const IpcMessage& reply)
{
    const QString error = reply.fieldMap(1).value(QStringLiteral("error")).toString();
    AsyncMessageBox::warning(this, tr("My ed3k Folders"), error.isEmpty() ? what : what + QLatin1Char('\n') + error);
}

void Ed3kOwnSetsView::controlWith(int action, const QString& id, const QCborValue& arg, const QString& failed)
{
    if (!m_ipc)
        return;
    IpcMessage req(IpcMsgType::Ed3kOwnSetControl);
    req.append(qint64(action));
    req.append(id);
    req.append(arg);
    m_ipc->sendRequest(std::move(req), [self = QPointer(this), failed](const IpcMessage& r) {
        if (self && !r.fieldBool(0))
            self->showError(failed, r);
    });
}

void Ed3kOwnSetsView::editOpenRules(const QString& id)
{
    const QCborMap row = rowOf(id);
    const auto rules = Ed3kSetRulesDialog::ask(this, row.value(QStringLiteral("open")).toMap(), row.value(QStringLiteral("title")).toString());
    if (rules)
        controlWith(6, id, *rules, tr("The rules of visitor parts were not set."));
}

void Ed3kOwnSetsView::editCoOwners(const QString& id)
{
    if (!m_ipc)
        return;
    const QCborMap row = rowOf(id);
    // the first key is this node's own
    QStringList others;
    const QCborArray keys = row.value(QStringLiteral("coOwners")).toArray();
    for (qsizetype i = 1; i < keys.size(); ++i)
        others << keys.at(i).toString();
    bool ok = false;
    const QString text = QInputDialog::getMultiLineText(this, tr("Co-owners"),
                                                        tr("Co-owner keys, one per line (they find theirs under My Author Keys). Each "
                                                           "co-owner publishes new versions of the folder on their own. Empty: "
                                                           "you alone."),
                                                        others.join(QLatin1Char('\n')), &ok);
    if (!ok)
        return;
    QStringList list;
    for (const QString& l : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        if (!l.trimmed().isEmpty())
            list << l.trimmed();
    IpcMessage req(IpcMsgType::Ed3kOwnSetControl);
    req.append(qint64(7));
    req.append(id);
    req.append(QCborArray::fromStringList(list));
    m_ipc->sendRequest(std::move(req), [self = QPointer(this), empty = list.isEmpty()](const IpcMessage& r) {
        if (!self)
            return;
        if (!r.fieldBool(0)) {
            self->showError(tr("The co-owners were not set."), r);
            return;
        }
        const QString invite = r.fieldMap(1).value(QStringLiteral("invite")).toString();
        if (empty || invite.isEmpty())
            return;
        QApplication::clipboard()->setText(invite);
        AsyncMessageBox::information(self, tr("Co-owners"),
                                     tr("The invitation was copied to the clipboard. Send it to the co-owners; they open it "
                                        "with Join as Co-owner."));
    });
}

void Ed3kOwnSetsView::handOverFolder(const QString& id)
{
    const auto mount = Ed3kSetMountDialog::ask(this);
    if (mount)
        controlWith(8, id, *mount, tr("The folder was not handed over."));
}

void Ed3kOwnSetsView::takeBackFolder(const QString& id, const QString& path)
{
    if (QMessageBox::question(this, tr("Take Back Folder"), tr("Take back \"%1\"? It leaves the folder with the next version.").arg(path))
        == QMessageBox::Yes)
        controlWith(9, id, path, tr("The folder was not taken back."));
}

void Ed3kOwnSetsView::editPartCert(const QString& id)
{
    const QCborMap row = rowOf(id);
    const QString name = row.value(QStringLiteral("certName")).toString();
    bool ok = false;
    const QString cert = QInputDialog::getText(this, tr("Certificate"),
                                               (name.isEmpty() ? tr("No certificate yet.") : tr("Certified as \"%1\".").arg(name))
                                                   + QLatin1Char('\n')
                                                   + tr("Send the issuer your author key (Copy Author Key), then paste the "
                                                        "certificate here. Empty: none."),
                                               QLineEdit::Normal, {}, &ok);
    if (ok)
        controlWith(10, id, cert.trimmed(), tr("The certificate was not taken."));
}

void Ed3kOwnSetsView::issueCert(QWidget* parent)
{
    const auto in = Ed3kIssueCertDialog::ask(parent);
    if (!in || !m_ipc)
        return;
    IpcMessage req(IpcMsgType::IssueEd3kCert);
    req.append(in->value(QStringLiteral("authorKey")).toString());
    req.append(in->value(QStringLiteral("name")).toString());
    req.append(in->value(QStringLiteral("days")).toInteger());
    m_ipc->sendRequest(std::move(req), [self = QPointer(this), parent = QPointer(parent)](const IpcMessage& r) {
        if (!self)
            return;
        if (!r.fieldBool(0)) {
            self->showError(tr("No certificate was issued."), r);
            return;
        }
        QApplication::clipboard()->setText(r.fieldMap(1).value(QStringLiteral("cert")).toString());
        AsyncMessageBox::information(parent ? parent.data() : self.data(), tr("Issue Certificate"),
                                     tr("The certificate was copied to the clipboard. Send it to the author."));
    });
}

void Ed3kOwnSetsView::joinCoOwner(QWidget* parent)
{
    if (!m_ipc)
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetEd3kAuthorKeys), [self = QPointer(this), parent = QPointer(parent)](const IpcMessage& r) {
        if (!self || !self->m_ipc || !r.fieldBool(0))
            return;
        // not inside the reply: the dialog runs its own event loop
        QTimer::singleShot(0, self, [self, parent, key = r.fieldMap(1).value(QStringLiteral("coOwnerKey")).toString()] {
            const auto in = Ed3kJoinCoOwnerDialog::ask(parent ? parent.data() : self.data(), key);
            if (!in || !self || !self->m_ipc)
                return;
            IpcMessage req(IpcMsgType::JoinEd3kCoOwner);
            req.append(in->value(QStringLiteral("invite")).toString());
            req.append(in->value(QStringLiteral("title")).toString());
            req.append(in->value(QStringLiteral("folder")).toString());
            req.append(QCborArray{});
            self->m_ipc->sendRequest(std::move(req), [self](const IpcMessage& a) {
                if (self && !a.fieldBool(0))
                    self->showError(tr("The folder was not joined."), a);
            });
        });
    });
}

void Ed3kOwnSetsView::showAuthorKeys(QWidget* parent)
{
    if (!m_ipc)
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetEd3kAuthorKeys), [self = QPointer(this), parent = QPointer(parent)](const IpcMessage& r) {
        if (!self)
            return;
        if (!r.fieldBool(0)) {
            self->showError(tr("The keys are not available."), r);
            return;
        }
        const QCborMap m = r.fieldMap(1);
        QStringList items{tr("Co-owner key: %1").arg(m.value(QStringLiteral("coOwnerKey")).toString()),
                          tr("Issuer key: %1").arg(m.value(QStringLiteral("issuerKey")).toString())};
        // not inside the reply: the dialog runs its own event loop
        QTimer::singleShot(0, self, [self, parent, items] {
            bool ok = false;
            const QString chosen = QInputDialog::getItem(parent ? parent.data() : self.data(), tr("My Author Keys"),
                                                         tr("Owners add your co-owner key; folders name your issuer key to take "
                                                            "authors you certify. Copy:"),
                                                         items, 0, false, &ok);
            if (ok)
                QApplication::clipboard()->setText(chosen.section(QStringLiteral(": "), 1));
        });
    });
}

} // namespace eMule
