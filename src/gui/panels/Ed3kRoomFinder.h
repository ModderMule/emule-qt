#pragma once

/// @file Ed3kRoomFinder.h
/// @brief The "Find rooms (ed3k)" tab of the IRC panel, the ed3k counterpart of "Channels":
/// public rooms their owners list (searched by words) and rooms friends recommend
/// (room.md §5.1, §5.2; IPC 1254-1256). It only asks; the panel joins.

#include <QCborArray>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <functional>

class QLabel;
class QLineEdit;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class IpcClient;

class Ed3kRoomFinder : public QWidget {
    Q_OBJECT

public:
    explicit Ed3kRoomFinder(IpcClient* ipc, QWidget* parent = nullptr);

    /// Whether the user is in the room of a link, for the "joined" mark.
    void setMemberCheck(std::function<bool(const QString& link)> check);
    /// The rooms the user is in changed.
    void refreshMembership();

signals:
    void joinRequested(const QString& link);
    /// Join, but ask the nick for this room.
    void joinAsRequested(const QString& link);

protected:
    /// First time on screen: friends are asked once.
    void showEvent(QShowEvent* event) override;

private:
    void refresh();
    void setFound(const QCborArray& rooms);
    void search();
    void askFriends();
    /// Drops the rooms searches found; friends' rooms stay.
    void clearSearch();
    /// The friends button: greyed while a search runs and 5 min after, its tooltip says why.
    void updateButtons();
    void showMenu(const QPoint& pos);
    [[nodiscard]] QString selectedLink() const;

    QPointer<IpcClient> m_ipc;
    QLineEdit* m_words = nullptr;
    QPushButton* m_search = nullptr;
    QPushButton* m_friends = nullptr;
    QLabel* m_status = nullptr;
    QPushButton* m_clear = nullptr;   ///< shown while rows from a search are listed
    QTreeWidget* m_tree = nullptr;
    QTimer m_again;                ///< friends may be asked again then
    std::function<bool(const QString&)> m_isMember;
    bool m_searching = false;
    bool m_asking = false;
    qint64 m_friendsNext = 0;      ///< Unix s, 0 = now
    int m_friendsAsked = 0;        ///< of the last round
    int m_friendsAnswered = 0;
    bool m_noFriends = false;
    bool m_askedLast = false;      ///< friends, not Kad: the status tells how many answered
    bool m_shownOnce = false;
    bool m_searched = false;       ///< a search was started here
};

} // namespace eMule
