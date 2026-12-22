#pragma once

/// @file AddTorrentDialog.h
/// @brief Add BitTorrent magnet links (one per line) or picked .torrent files.
///
/// Both modes share the PasteTextDialog shape plus a category box, a "Save to" row, "Start
/// paused", "Stop after metadata" and "I2P only". A category with its own folder saves there
/// when "Save to" is empty. Files travel as their bytes, never their path: the daemon may run
/// on another machine (same rule as UsenetPanel::addNzbFile).
///
/// Files mode shows a tree instead of the box: one row per .torrent, its files
/// under it with check boxes (InspectTorrentFile). Magnets have no file list yet.

#include "dialogs/PasteTextDialog.h"

#include <QByteArray>
#include <QHash>
#include <QList>

class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class IpcClient;

class AddTorrentDialog : public PasteTextDialog {
    Q_OBJECT

public:
    enum class Mode { Magnets, Files };

    /// @p items: magnets to pre-fill (Magnets) or the picked paths (Files).
    /// @p categories: the user's categories, index 0 first (CategoryTabBar::categoryNames);
    /// empty = no category box. @p category: the one picked at first.
    AddTorrentDialog(IpcClient* ipc, Mode mode, const QStringList& items = {},
                     QWidget* parent = nullptr, const QStringList& categories = {},
                     NewCategoryFn newCategory = {}, int category = 0);

    /// Cap per paste, as AddNzbUrlDialog has.
    static constexpr int kMaxItems = 100;
    /// Chrome::optionLabels indexes
    static constexpr int kStopOption = 0;
    static constexpr int kI2pOption = 1;

protected:
    void onAccepted() override;

private:
    /// Asks the core which of @p keys it removed before (GetTorrentKnownTypes, kept while
    /// "remember cancelled downloads"); those only after a Yes, as an eD2K paste does.
    void confirmAndSend(const QStringList& keys, const QHash<QString, QByteArray>& fileData);
    void sendAll(const QStringList& keys, const QHash<QString, QByteArray>& fileData);

    /// Files mode: read the picked files, one tree row each, ask the core for their files.
    void buildFileTree();
    void inspect(const QString& path);
    /// A greyed, uncheckable line under @p root in place of its files.
    void showNote(QTreeWidgetItem* root, const QString& text);

    IpcClient* m_ipc = nullptr;
    Mode m_mode;
    QStringList m_paths;
    QHash<QString, QByteArray> m_fileData;   ///< Files mode: bytes read on open, by path
    QHash<QString, QList<int>> m_wanted;     ///< Files mode: file indices to download; absent = all
    QTreeWidget* m_tree = nullptr;           ///< Files mode only
    QHash<QString, QTreeWidgetItem*> m_roots;   ///< path -> its torrent row
};

} // namespace eMule
