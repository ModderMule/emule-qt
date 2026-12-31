#pragma once

/// @file Ed3kRoomList.h
/// @brief The "Rooms (ed3k)" tab of the IRC panel, next to "Channels": the ed3k rooms the
/// user is in (GetEd3kRooms), with Join by link, Create, Leave, Copy link and the room
/// actions of the user's role. It only asks; the panel does the work (IrcPanelEd3k.cpp).

#include <QCborArray>
#include <QCborMap>
#include <QIcon>
#include <QSet>
#include <QWidget>

class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class Ed3kRoomList : public QWidget {
    Q_OBJECT

public:
    enum class Action {
        Open,           ///< show the room's tab
        Join,           ///< join by a link
        JoinAs,         ///< join by a link, asks the nick for this room
        Create,
        Leave,
        CopyLink,
        CopyMemberKey,  ///< what a newcomer of a closed room sends a moderator
        ExportIdentity, ///< the member key as link and QR code, for a phone
        ImportAdmit,
        AdmitKey,       ///< moderator: a pasted member key
        NewGeneration,  ///< moderator of a closed room
        EditInfo,       ///< owner
        ChangeNick,
        Recommend,      ///< a listed public room to friends, or no longer
        Paste,          ///< join the room link on the clipboard; the link goes as @p room
        Mute,           ///< toggle: no toolbar "!", alert or sound, tab and row only blue (GUI only)
    };

    explicit Ed3kRoomList(QWidget* parent = nullptr);

    /// Menu/button icon of an action, shared with the room tab's nick menu.
    [[nodiscard]] static QIcon actionIcon(Action action);

    /// The rows of GetEd3kRooms.
    void setRooms(const QCborArray& rooms);
    [[nodiscard]] const QCborArray& rooms() const { return m_rooms; }
    /// Rooms (hex) with no tab: unread posts red rows, posts of muted rooms blue, as a tab would be.
    void setUnread(const QSet<QString>& rooms, const QSet<QString>& activity = {});

signals:
    /// @p room hex; empty for Join, JoinAs and Create; the link for Paste.
    void actionRequested(Ed3kRoomList::Action action, const QString& room);

private:
    void showMenu(const QPoint& pos);
    [[nodiscard]] QString selectedRoom() const;
    /// The first ed3k:room? link on the clipboard, or empty.
    [[nodiscard]] static QString clipboardRoomLink();
    /// Texts of one room row (GetEd3kRooms).
    void fillItem(QTreeWidgetItem* item, const QCborMap& r) const;

    QTreeWidget* m_tree = nullptr;
    QCborArray m_rooms;
};

} // namespace eMule
