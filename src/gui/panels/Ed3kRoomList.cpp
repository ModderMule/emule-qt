#include "pch.h"
/// @file Ed3kRoomList.cpp
/// @brief The "Rooms (ed3k)" tab — implementation.

#include "panels/Ed3kRoomList.h"

#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "app/SkinIcons.h"
#include "app/UiState.h"
#include "utils/Appearance.h"
#include "utils/Clipboard.h"
#include "utils/ListActivation.h"

#include <QBrush>
#include <QCborMap>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QMenu>
#include <QPushButton>
#include <QVBoxLayout>

namespace eMule {

Ed3kRoomList::Ed3kRoomList(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 2, 0, 0);
    layout->setSpacing(2);

    auto* buttons = new QHBoxLayout;
    auto* join = new QPushButton(actionIcon(Action::Join), tr("Join by link..."), this);
    auto* create = new QPushButton(actionIcon(Action::Create), tr("Create..."), this);
    buttons->addWidget(join);
    buttons->addWidget(create);
    buttons->addStretch();
    layout->addLayout(buttons);
    connect(join, &QPushButton::clicked, this, [this] { emit actionRequested(Action::Join, {}); });
    connect(create, &QPushButton::clicked, this, [this] { emit actionRequested(Action::Create, {}); });

    // as the channel list (MFC CIrcChannelListCtrl): a double click opens
    auto* tree = new ListTreeWidget(this);
    tree->setHeaderLabels({tr("Room"), tr("Nick"), tr("Members"), tr("Kind"), tr("State")});
    tree->setRootIsDecorated(false);
    tree->setSelectionMode(QAbstractItemView::SingleSelection);
    tree->setSortingEnabled(true);
    tree->header()->setStretchLastSection(true);
    tree->bindColumns(QStringLiteral("ircEd3kRoomList"), {220, 110, 70, 140, 200});
    tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(tree, &QTreeWidget::itemDoubleClicked, this, [this] {
        if (const QString room = selectedRoom(); !room.isEmpty())
            emit actionRequested(Action::Open, room);
    });
    connect(tree, &QWidget::customContextMenuRequested, this, &Ed3kRoomList::showMenu);
    ListKeyHandlers keys;
    keys.paste = [this] {
        if (const QString link = clipboardRoomLink(); !link.isEmpty())
            emit actionRequested(Action::Paste, link);
    };
    bindListKeys(tree, std::move(keys));
    layout->addWidget(tree, 1);
    m_tree = tree;
}

void Ed3kRoomList::setRooms(const QCborArray& rooms)
{
    m_rooms = rooms;
    // items updated in place: a clear() between the two clicks of a double click
    // swallows it, and drops the selection
    QHash<QString, QCborMap> byRoom;
    for (const QCborValue& v : rooms) {
        const QCborMap r = v.toMap();
        byRoom.insert(r.value(QStringLiteral("room")).toString(), r);
    }
    m_tree->setSortingEnabled(false);
    for (int i = m_tree->topLevelItemCount() - 1; i >= 0; --i) {
        QTreeWidgetItem* item = m_tree->topLevelItem(i);
        const QString room = item->data(0, Qt::UserRole).toString();
        if (const auto it = byRoom.constFind(room); it != byRoom.cend()) {
            fillItem(item, *it);
            byRoom.erase(it);
        } else {
            delete item;
        }
    }
    for (const QCborValue& v : rooms) {
        const QCborMap r = v.toMap();
        if (byRoom.contains(r.value(QStringLiteral("room")).toString()))
            fillItem(new SortableTreeItem(m_tree), r);
    }
    m_tree->setSortingEnabled(true);
}

void Ed3kRoomList::setUnread(const QSet<QString>& rooms, const QSet<QString>& activity)
{
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = m_tree->topLevelItem(i);
        const QString room = item->data(0, Qt::UserRole).toString();
        // red = unread, blue = a muted room's posts (as the tab colours)
        const QVariant color = rooms.contains(room)    ? QVariant(QBrush(roleColor(TextRole::Error)))
                             : activity.contains(room) ? QVariant(QBrush(roleColor(TextRole::Info)))
                                                       : QVariant();
        for (int c = 0; c < m_tree->columnCount(); ++c)
            item->setData(c, Qt::ForegroundRole, color);
    }
}

QIcon Ed3kRoomList::actionIcon(Action action)
{
    const auto icon = [](const char* name) { return skinIcon(QStringLiteral(":/icons/") + QLatin1StringView(name)); };
    switch (action) {
    case Action::Open:          return icon("IRC.ico");
    case Action::Join:
    case Action::JoinAs:        return icon("Ed3k.ico");
    case Action::Paste:         return icon("eD2kLinkPaste.ico");
    case Action::Create:        return icon("ListAdd.ico");
    case Action::Leave:         return icon("Exit.ico");
    case Action::CopyLink:      return icon("eD2kLink.ico");
    case Action::CopyMemberKey: return icon("Copy.ico");
    case Action::ExportIdentity: return icon("UserDetails.ico");
    case Action::ImportAdmit:   return icon("Import.ico");
    case Action::AdmitKey:      return icon("UserAdd.ico");
    case Action::NewGeneration: return icon("Security.ico");
    case Action::EditInfo:      return icon("Info.ico");
    case Action::ChangeNick:    return icon("Rename.ico");
    case Action::Recommend:     return icon("Friends1.ico");
    case Action::Mute:          return icon("Spam.ico");
    }
    return {};
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kRoomList::showMenu(const QPoint& pos)
{
    const QString room = selectedRoom();
    QCborMap row;
    for (const QCborValue& v : std::as_const(m_rooms))
        if (v.toMap().value(QStringLiteral("room")).toString() == room)
            row = v.toMap();
    const bool has = !room.isEmpty();
    const bool mod = row.value(QStringLiteral("moderator")).toBool();
    const bool closed = row.value(QStringLiteral("closed")).toBool();

    QMenu menu(this);
    const auto add = [&](const QString& text, Action a, bool enabled) {
        QAction* act = menu.addAction(actionIcon(a), text, this, [this, a, room] { emit actionRequested(a, room); });
        act->setEnabled(enabled);
        return act;
    };
    menu.setDefaultAction(add(tr("Open"), Action::Open, has));
    menu.addSeparator();
    add(tr("Join by link..."), Action::Join, true);
    add(tr("Join with name..."), Action::JoinAs, true);
    // the link goes in place of a room (actionRequested)
    const QString pasted = clipboardRoomLink();
    menu.addAction(actionIcon(Action::Paste), tr("Paste room link"), this,
                   [this, pasted] { emit actionRequested(Action::Paste, pasted); })
        ->setEnabled(!pasted.isEmpty());
    add(tr("Create..."), Action::Create, true);
    add(tr("Leave"), Action::Leave, has);
    QAction* mute = add(tr("Mute"), Action::Mute, has);
    mute->setCheckable(true);
    mute->setChecked(has && theUiState.roomMuted(room));
    mute->setToolTip(tr("New posts only turn the tab and the row blue: no \"!\" on the toolbar, no alert or sound, "
                        "and a closed tab stays closed"));
    menu.addSeparator();
    add(tr("Copy link"), Action::CopyLink, has);
    add(tr("Change nick..."), Action::ChangeNick, has);
    add(tr("Copy my member key"), Action::CopyMemberKey, has);
    add(tr("Export identity..."), Action::ExportIdentity, has)
        ->setToolTip(tr("Your secret key of this room as link and QR code: a phone then posts as the same member"));
    // room.md §5.2: only rooms their owner lists, never an anonymous or secret one
    const bool recommended = row.value(QStringLiteral("recommended")).toBool();
    const bool listed = row.value(QStringLiteral("listed")).toBool();
    QAction* rec = add(tr("Recommend to friends"), Action::Recommend, has && (listed || recommended));
    rec->setCheckable(true);
    rec->setChecked(recommended);
    menu.setToolTipsVisible(true);
    rec->setToolTip(listed ? tr("Friends that search for rooms see that you recommend it")
                           : tr("Only public rooms their owner lists can be recommended"));
    // #17 (batch 12 ruling): the room info says closed/moderated, or a member refused us
    // as not admitted; not every room with a secret
    // was: has && row.value(QStringLiteral("private")).toBool() && !mod
    const bool importable = closed || row.value(QStringLiteral("moderated")).toBool() || row.value(QStringLiteral("notAdmitted")).toBool();
    add(tr("Import admit..."), Action::ImportAdmit, has && importable && !mod);
    if (mod) {
        menu.addSeparator();
        add(tr("Admit a member key..."), Action::AdmitKey, true);
        add(tr("New generation"), Action::NewGeneration, closed);
    }
    if (row.value(QStringLiteral("owner")).toBool())
        add(tr("Room info..."), Action::EditInfo, true);
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

void Ed3kRoomList::fillItem(QTreeWidgetItem* item, const QCborMap& r) const
{
    const QString room = r.value(QStringLiteral("room")).toString();
    const QString title = r.value(QStringLiteral("title")).toString();
    item->setText(0, title.isEmpty() ? room.left(16) : title);
    item->setIcon(0, skinIcon(QStringLiteral(":/icons/IRC.ico")));
    item->setData(0, Qt::UserRole, room);
    item->setText(1, r.value(QStringLiteral("nick")).toString());
    const int members = int(r.value(QStringLiteral("members")).toArray().size());
    item->setText(2, QString::number(members));
    item->setData(2, SortRole, members);
    item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    QStringList kind;
    if (r.value(QStringLiteral("closed")).toBool())
        kind << tr("Closed");
    else if (r.value(QStringLiteral("private")).toBool())
        kind << tr("Private");
    else
        kind << tr("Public");
    if (r.value(QStringLiteral("moderated")).toBool())
        kind << tr("moderated");
    if (r.value(QStringLiteral("listed")).toBool())
        kind << tr("listed");
    if (r.value(QStringLiteral("recommended")).toBool())
        kind << tr("recommended");
    // hops.md §1: which key the room is under
    if (r.value(QStringLiteral("key")).toString() == QLatin1String("Anonymous"))
        kind << tr("anonymous");
    if (r.value(QStringLiteral("owner")).toBool())
        kind << tr("owner");
    else if (r.value(QStringLiteral("moderator")).toBool())
        kind << tr("moderator");
    if (theUiState.roomMuted(room))
        kind << tr("muted");
    item->setText(3, kind.join(QStringLiteral(", ")));
    QString state;
    const int neighbours = int(r.value(QStringLiteral("neighbours")).toInteger());
    if (r.value(QStringLiteral("waitingHide")).toBool())
        state = tr("Waiting for hiding to be on");
    else if (r.value(QStringLiteral("notAdmitted")).toBool())
        state = tr("Not admitted: send your member key to a moderator");
    else if (r.value(QStringLiteral("keyMissing")).toBool())
        state = tr("Waiting for the room key");
    else if (neighbours > 0)
        state = tr("Joined (%n neighbour(s))", nullptr, neighbours);
    else
        state = tr("Looking for members");
    item->setText(4, state);
}

QString Ed3kRoomList::clipboardRoomLink()
{
    return Clipboard::firstLink(QLatin1StringView("ed3k:room?"));
}

QString Ed3kRoomList::selectedRoom() const
{
    const auto items = m_tree->selectedItems();
    return items.isEmpty() ? QString() : items.first()->data(0, Qt::UserRole).toString();
}

} // namespace eMule
