#pragma once

/// @file Ed3kOwnSetsView.h
/// @brief "My ed3k Sets" in the Shared Files window (batch 15, IPC 1145-1148): the user's own
/// sets as rows (title, files, size, version, kind, sale) in place of the file list while the
/// tree node is selected. Row menu: Publish New Version, Copy Link (a hidden set's link is a
/// key: fetched with GetEd3kOwnSetLink, never logged), Rename, Sell… / Change Terms…, Stop
/// Selling / Resume Selling (Ed3kSellControl 4/5), Unpublish (asks), Share Under … Key (hops.md
/// §1: a version refused for files under the other key; asked once when the refusal arrives).
/// Several authors (multi-author-set.md): Visitor Parts… (§3.1 rules), Co-owners… (§1, the
/// invitation copied), Hand Over Folder… / Take Back Folder (§2 mounts), and for a part
/// Certificate… and Copy Author Key; panel menu: Issue Certificate…, Join as Co-owner…, My
/// Author Keys…

#include <QCborArray>
#include <QCborValue>
#include <QSet>
#include <QWidget>

class QMenu;
class QTreeWidget;

namespace eMule {

namespace Ipc {
class IpcMessage;
}
class IpcClient;

class Ed3kOwnSetsView : public QWidget {
    Q_OBJECT

public:
    explicit Ed3kOwnSetsView(QWidget* parent = nullptr);

    void setIpcClient(IpcClient* ipc);
    /// GetEd3kOwnSets again.
    void refresh();
    /// The rows last fetched (GetEd3kOwnSets sets).
    [[nodiscard]] const QCborArray& rows() const { return m_rows; }
    /// Shows @p sets (GetEd3kOwnSets / PushEd3kOwnSetsChanged rows).
    void showRows(const QCborArray& sets);
    [[nodiscard]] QTreeWidget* list() const { return m_list; }

    /// "Publish New Version…" of the Collection menu: the user picks one of the sets.
    void choosePublishNewVersion(QWidget* parent);
    /// Adds the actions of set @p id to @p menu (the row menu).
    void addSetActions(QMenu* menu, const QString& id);
    /// Adds the actions of no one set (issuer, co-owner) to @p menu (the tree node's menu).
    void addPanelActions(QMenu* menu, QWidget* parent);

private:
    void onContextMenu(const QPoint& pos);
    [[nodiscard]] QCborMap rowOf(const QString& id) const;
    void control(int action, const QString& id, const QString& title = {});
    void copyLink(const QString& id);
    /// Save .ed3kset File…: the manifest, for a website or a forum, as a .torrent is
    void saveFile(const QString& id);
    void rename(const QString& id);
    /// the file types suggested to followers (file-set.md §5.3, Ed3kOwnSetControl 5)
    void editExts(const QString& id);
    void sell(const QString& id);
    void stopOrResume(const QString& id);
    void unpublish(const QString& id);
    /// Asks, then Ed3kOwnSetControl 4: the set under @p key ("Node" / "Anonymous").
    void shareUnderKey(const QString& id, const QString& key);
    void showError(const QString& what, const Ipc::IpcMessage& reply);
    // multi-author-set.md
    void editOpenRules(const QString& id);
    void editCoOwners(const QString& id);
    void handOverFolder(const QString& id);
    void takeBackFolder(const QString& id, const QString& path);
    void editPartCert(const QString& id);
    void issueCert(QWidget* parent);
    void joinCoOwner(QWidget* parent);
    void showAuthorKeys(QWidget* parent);
    /// Ed3kOwnSetControl @p action with field 2 @p arg
    void controlWith(int action, const QString& id, const QCborValue& arg, const QString& failed);

    IpcClient* m_ipc = nullptr;
    QTreeWidget* m_list = nullptr;
    QCborArray m_rows;
    /// "id/key" of refusals asked about already (each once)
    QSet<QString> m_keyAsked;
};

} // namespace eMule
