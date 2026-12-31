#include "pch.h"
/// @file Ed3kRoomFinder.cpp
/// @brief The "Find rooms (ed3k)" tab — implementation.

#include "panels/Ed3kRoomFinder.h"

#include "IpcMessage.h"
#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "controls/AbstractListView.h"
#include "controls/SortableItems.h"
#include "utils/Clipboard.h"
#include "utils/DateTimeFormat.h"

#include <QCborMap>
#include <QDateTime>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QPushButton>
#include <QShowEvent>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;

namespace {

constexpr int kErrBusy = -16;
constexpr int kErrNotFound = -18;
constexpr int kSearchedRole = Qt::UserRole + 1;   ///< column 0: found by a search (Kad, own match)

bool okReply(const IpcMessage& r)
{
    return r.isValid() && r.fieldBool(0);
}

qint64 errorOf(const IpcMessage& r)
{
    return r.isValid() ? r.fieldMap(1).value(QStringLiteral("error")).toInteger() : 0;
}

} // namespace

Ed3kRoomFinder::Ed3kRoomFinder(IpcClient* ipc, QWidget* parent)
    : QWidget(parent)
    , m_ipc(ipc)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 2, 0, 0);
    layout->setSpacing(2);

    auto* bar = new QHBoxLayout;
    m_words = new QLineEdit(this);
    m_words->setObjectName(QStringLiteral("roomFinderWords"));
    m_words->setPlaceholderText(tr("Words of the room title"));
    m_words->setClearButtonEnabled(true);
    m_words->setMaximumWidth(320);
    m_search = new QPushButton(skinIcon(QStringLiteral(":/icons/SearchKad.ico")), tr("Search"), this);
    m_search->setObjectName(QStringLiteral("roomFinderSearch"));
    m_search->setToolTip(tr("Search Kad for rooms their owners list publicly"));
    m_friends = new QPushButton(skinIcon(QStringLiteral(":/icons/Friends1.ico")), tr("Search friends' rooms"), this);
    m_friends->setObjectName(QStringLiteral("roomFinderFriends"));
    m_status = new QLabel(this);
    m_clear = new QPushButton(tr("Clear"), this);
    m_clear->setObjectName(QStringLiteral("roomFinderClear"));
    m_clear->setToolTip(tr("Remove the rooms found by searching. Rooms your friends recommend stay"));
    m_clear->hide();
    bar->addWidget(m_words, 1);
    bar->addWidget(m_search);
    bar->addWidget(m_friends);
    bar->addSpacing(8);
    bar->addWidget(m_status);
    bar->addWidget(m_clear);
    bar->addStretch(1);
    layout->addLayout(bar);

    auto* tree = new ListTreeWidget(this);
    tree->setHeaderLabels({tr("Room"), tr("Topic"), tr("Kind"), tr("Source"), tr("Listed until")});
    tree->setRootIsDecorated(false);
    tree->setSelectionMode(QAbstractItemView::SingleSelection);
    tree->setSortingEnabled(true);
    tree->sortByColumn(0, Qt::AscendingOrder);
    tree->header()->setStretchLastSection(true);
    tree->bindColumns(QStringLiteral("ircEd3kRoomFinder"), {220, 300, 140, 160, 120});
    tree->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tree = tree;
    layout->addWidget(tree, 1);

    connect(m_search, &QPushButton::clicked, this, &Ed3kRoomFinder::search);
    connect(m_words, &QLineEdit::returnPressed, this, &Ed3kRoomFinder::search);
    connect(m_words, &QLineEdit::textChanged, this, &Ed3kRoomFinder::updateButtons);
    connect(m_friends, &QPushButton::clicked, this, &Ed3kRoomFinder::askFriends);
    connect(m_clear, &QPushButton::clicked, this, &Ed3kRoomFinder::clearSearch);
    connect(tree, &QTreeWidget::itemDoubleClicked, this, [this] {
        if (const QString link = selectedLink(); !link.isEmpty())
            emit joinRequested(link);
    });
    connect(tree, &QWidget::customContextMenuRequested, this, &Ed3kRoomFinder::showMenu);
    m_again.setSingleShot(true);
    connect(&m_again, &QTimer::timeout, this, &Ed3kRoomFinder::updateButtons);
    if (m_ipc) {
        connect(m_ipc, &IpcClient::ed3kRoomDirectoryChanged, this, &Ed3kRoomFinder::refresh);
        connect(m_ipc, &IpcClient::connected, this, &Ed3kRoomFinder::refresh);
    }
    updateButtons();
}

void Ed3kRoomFinder::setMemberCheck(std::function<bool(const QString& link)> check)
{
    m_isMember = std::move(check);
}

void Ed3kRoomFinder::refreshMembership()
{
    const QIcon joined = skinIcon(QStringLiteral(":/icons/IRC.ico"));
    const QIcon other = skinIcon(QStringLiteral(":/icons/Ed3k.ico"));
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = m_tree->topLevelItem(i);
        const bool member = m_isMember && m_isMember(item->data(0, Qt::UserRole).toString());
        item->setIcon(0, member ? joined : other);
        QFont f = item->font(0);
        f.setBold(member);
        item->setFont(0, f);
    }
}

void Ed3kRoomFinder::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (m_shownOnce || !m_ipc || !m_ipc->isConnected())
        return;
    m_shownOnce = true;
    askFriends();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kRoomFinder::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->requestEd3kRoomDirectory(this, [self = QPointer(this)](const IpcMessage& r) {
        if (!self || !okReply(r))
            return;
        const QCborMap d = r.fieldMap(1);
        self->m_searching = d.value(QStringLiteral("searching")).toBool();
        self->m_asking = d.value(QStringLiteral("asking")).toBool();
        self->m_friendsNext = d.value(QStringLiteral("friendsNext")).toInteger();
        self->m_friendsAsked = int(d.value(QStringLiteral("friendsAsked")).toInteger());
        self->m_friendsAnswered = int(d.value(QStringLiteral("friendsAnswered")).toInteger());
        self->setFound(d.value(QStringLiteral("rooms")).toArray());
        self->updateButtons();
    });
}

void Ed3kRoomFinder::setFound(const QCborArray& rooms)
{
    // updated in place: the selection stays
    QHash<QString, QTreeWidgetItem*> held;
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i)
        held.insert(m_tree->topLevelItem(i)->data(0, Qt::UserRole).toString(), m_tree->topLevelItem(i));
    m_tree->setSortingEnabled(false);
    for (const QCborValue& v : rooms) {
        const QCborMap r = v.toMap();
        const QString link = r.value(QStringLiteral("link")).toString();
        QTreeWidgetItem* item = held.take(link);
        if (!item) {
            item = new SortableTreeItem(m_tree);
            item->setData(0, Qt::UserRole, link);
        }
        const QString title = r.value(QStringLiteral("title")).toString();
        const QString about = r.value(QStringLiteral("about")).toString();
        item->setText(0, title.isEmpty() ? tr("(no title)") : title);
        item->setText(1, about.simplified());
        item->setToolTip(0, title.toHtmlEscaped());
        item->setToolTip(1, about.isEmpty() ? QString() : QStringLiteral("<p>%1</p>").arg(about.left(1024).toHtmlEscaped()));
        QStringList kind;
        if (r.value(QStringLiteral("moderated")).toBool())
            kind << tr("moderated");
        if (r.value(QStringLiteral("media")).toBool())
            kind << tr("media");
        if (r.value(QStringLiteral("marked")).toBool())
            kind << tr("marked by a filter list");
        item->setText(2, kind.join(QStringLiteral(", ")));
        QStringList source;
        if (r.value(QStringLiteral("official")).toBool())
            source << tr("official");
        if (r.value(QStringLiteral("own")).toBool())
            source << tr("own room");
        for (const QCborValue& f : r.value(QStringLiteral("friends")).toArray())
            source << f.toString();
        if (r.value(QStringLiteral("kad")).toBool())
            source << QStringLiteral("Kad");
        item->setText(3, source.join(QStringLiteral(", ")));
        item->setData(0, kSearchedRole, r.value(QStringLiteral("kad")).toBool() || r.value(QStringLiteral("own")).toBool());
        const qint64 until = r.value(QStringLiteral("until")).toInteger();
        item->setText(4, until > 0 ? QLocale().toString(QDateTime::fromSecsSinceEpoch(until).date(), QLocale::ShortFormat) : QString());
        item->setData(4, SortRole, until);
    }
    for (QTreeWidgetItem* gone : std::as_const(held))
        delete gone;
    m_tree->setSortingEnabled(true);
    refreshMembership();
}

void Ed3kRoomFinder::search()
{
    const QString words = m_words->text().trimmed();
    if (words.isEmpty() || m_searching || !m_ipc || !m_ipc->isConnected())
        return;
    m_searched = true;
    m_searching = true;
    m_askedLast = false;
    m_noFriends = false;
    updateButtons();
    m_ipc->findEd3kRooms(words, [self = QPointer(this)](const IpcMessage& r) {
        if (!self)
            return;
        if (!okReply(r)) {
            self->m_searching = false;
            self->updateButtons();
            self->m_status->setText(errorOf(r) == 0 ? tr("The ed3k node is not running") : tr("Enter a word of at least 3 characters"));
            return;
        }
        self->refresh();
    });
}

void Ed3kRoomFinder::askFriends()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_asking = true;
    m_askedLast = true;
    m_noFriends = false;
    updateButtons();
    m_ipc->askEd3kFriendRooms([self = QPointer(this)](const IpcMessage& r) {
        if (!self)
            return;
        if (!okReply(r)) {
            self->m_asking = false;
            // too soon: refresh() brings the time
            self->m_noFriends = errorOf(r) == kErrNotFound;
            if (errorOf(r) != kErrBusy)
                self->updateButtons();
        }
        self->refresh();
    });
}

void Ed3kRoomFinder::clearSearch()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_searched = false;
    m_ipc->findEd3kRooms(QString(), [self = QPointer(this)](const IpcMessage&) {
        if (self)
            self->refresh();
    });
}

void Ed3kRoomFinder::updateButtons()
{
    m_search->setEnabled(!m_searching && !m_words->text().trimmed().isEmpty());
    const qint64 wait = m_friendsNext - QDateTime::currentSecsSinceEpoch();
    QString why;
    if (m_asking)
        why = tr("A search for friends' rooms is running");
    else if (wait > 0)
        why = tr("Friends' rooms were searched less than 5 minutes ago. Available again at %1")
                  .arg(QLocale().toString(QDateTime::fromSecsSinceEpoch(m_friendsNext).time(), QLocale::ShortFormat));
    m_friends->setEnabled(why.isEmpty());
    m_friends->setToolTip(why.isEmpty() ? tr("Ask your ed3k friends which public rooms they recommend. Paired phones are not asked") : why);
    if (wait > 0)
        m_again.start(int(std::min<qint64>(wait, 3600) * 1000) + 500);

    const QString answered = m_askedLast && !m_noFriends && m_friendsAsked > 0
        ? tr("%1 of %n friend(s) answered", nullptr, m_friendsAsked).arg(m_friendsAnswered)
        : QString();
    const int count = m_tree->topLevelItemCount();
    if (m_searching)
        m_status->setText(tr("Searching Kad..."));
    else if (m_asking)
        m_status->setText(tr("Asking friends..."));
    else if (count > 0)
        m_status->setText(answered.isEmpty() ? tr("%n room(s)", nullptr, count)
                                             : tr("%n room(s)", nullptr, count) + QStringLiteral(", ") + answered);
    else if (m_noFriends)
        m_status->setText(tr("You have no ed3k friends yet. Search for a word instead"));
    else if (!answered.isEmpty())
        m_status->setText(tr("No rooms found") + QStringLiteral(", ") + answered);
    else if (m_searched)
        m_status->setText(tr("No rooms found"));
    else
        m_status->clear();

    bool searched = false;
    for (int i = 0; i < count && !searched; ++i)
        searched = m_tree->topLevelItem(i)->data(0, kSearchedRole).toBool();
    m_clear->setVisible(searched);
}

void Ed3kRoomFinder::showMenu(const QPoint& pos)
{
    const QString link = selectedLink();
    const bool member = m_isMember && !link.isEmpty() && m_isMember(link);
    QMenu menu(this);
    QAction* join = menu.addAction(skinIcon(QStringLiteral(":/icons/IRC.ico")), member ? tr("Open") : tr("Join..."), this,
                                   [this, link] { emit joinRequested(link); });
    join->setEnabled(!link.isEmpty());
    menu.setDefaultAction(join);
    menu.addAction(skinIcon(QStringLiteral(":/icons/Rename.ico")), tr("Join with name..."), this,
                   [this, link] { emit joinAsRequested(link); })
        ->setEnabled(!link.isEmpty() && !member);
    menu.addAction(skinIcon(QStringLiteral(":/icons/eD2kLink.ico")), tr("Copy link"), this, [link] { Clipboard::setText(link); })
        ->setEnabled(!link.isEmpty());
    menu.addSeparator();
    QAction* friends = menu.addAction(m_friends->icon(), m_friends->text(), this, &Ed3kRoomFinder::askFriends);
    friends->setEnabled(m_friends->isEnabled());
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

QString Ed3kRoomFinder::selectedLink() const
{
    const auto items = m_tree->selectedItems();
    return items.isEmpty() ? QString() : items.first()->data(0, Qt::UserRole).toString();
}

} // namespace eMule
