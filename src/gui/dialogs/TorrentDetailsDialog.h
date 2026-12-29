#pragma once

/// @file TorrentDetailsDialog.h
/// @brief The torrent inspector: Info, Activity and Options of one torrent, as
///        Transmission's inspector. Peers, Trackers and Files are lists in the
///        Torrents tab (TorrentListsPane), so they are not repeated here.
///
/// The row comes from the panel's TorrentListModel (pushed, ≤ 1 s old); the piece
/// availability and the options from GetTorrentDetails, polled while open. Modeless,
/// for the reason UsenetDetailsDialog gives: no nested event loop for a quit to unwind.

#include "dialogs/DetailDialog.h"

#include <QCborMap>
#include <QPointer>
#include <QString>

class QLabel;
class QPlainTextEdit;
class QTabWidget;

namespace eMule {
class ArchiveContentsView;
class ArchivePreviewPage;
class MediaInfoPage;
}
class QTextBrowser;
class QTimer;
class QToolButton;

namespace eMule {

class IpcClient;
class TorrentFilesView;
class TorrentListModel;
class TorrentOptionsForm;
class TorrentPieceGrid;
struct TorrentRow;

class TorrentDetailsDialog : public DetailDialog {
    Q_OBJECT

public:
    /// Tab order, for tests and the panel.
    enum Tab { TabInfo = 0, TabActivity, TabOptions, TabFiles, TabArchive, TabArchivePreview, TabMediaInfo };

    TorrentDetailsDialog(IpcClient* ipc, const TorrentListModel* model, const QString& torrentId,
                         QWidget* parent = nullptr);

    /// The torrent shown; the panel reuses an open dialog.
    [[nodiscard]] QString torrentId() const { return m_id; }
    /// Show another torrent (the walker, or the panel reusing the dialog).
    void setTorrentId(const QString& id);

    /// Apply one GetTorrentDetails reply for the torrent shown. Public for tests.
    void setDetails(const QCborMap& details) override;
    /// Archive Preview of file @p fileIndex: what the archive holds, as far as it is here.
    void showArchivePreview(int fileIndex);
    /// Archives and images (as eD2K's Archive Preview). Public for the panel.
    [[nodiscard]] static bool isArchive(const QString& fileName);
    [[nodiscard]] ArchivePreviewPage* previewPage() const { return m_preview; }
    [[nodiscard]] MediaInfoPage* mediaPage() const { return m_media; }
    /// Fill Info and Activity from a row. Public for tests.
    void setRow(const TorrentRow& row);

    [[nodiscard]] QTabWidget* tabs() const { return m_tabs; }
    [[nodiscard]] TorrentFilesView* filesView() const { return m_files; }
    [[nodiscard]] TorrentPieceGrid* pieceGrid() const { return m_grid; }
    /// The options the Options tab would send. Public for tests.
    [[nodiscard]] QCborMap optionsFromUi() const;

signals:
    /// SetTorrentOptions is about to go out. For tests.
    void optionsSent(const QCborMap& options);
    /// Files tab: as TorrentFilesView's
    void filesChanged();
    void previewRequested(const QString& torrentId, int fileIndex, const QString& fileName);
    void openFolderRequested(const QString& torrentId, const QString& folder);

private:
    QWidget* buildInfoTab();
    QWidget* buildActivityTab();
    QWidget* buildOptionsTab();
    void poll();
    void refreshRow();
    void applyOptions(const QCborMap& options);
    void onOptionsEdited();
    void sendOptions();
    void copyMagnet();

    IpcClient* m_ipc = nullptr;
    QPointer<const TorrentListModel> m_model;
    QString m_id;
    QString m_magnet;

    QLabel* m_icon = nullptr;
    QLabel* m_name = nullptr;
    QLabel* m_summary = nullptr;
    QLabel* m_note = nullptr;
    QTabWidget* m_tabs = nullptr;
    TorrentFilesView* m_files = nullptr;        ///< Files tab, as the pane under the list
    ArchiveContentsView* m_archive = nullptr;   ///< Archive tab (hoster.md §6.1)
    QTimer* m_pollTimer = nullptr;

    ArchivePreviewPage* m_preview = nullptr;    ///< Archive Preview tab
    MediaInfoPage* m_media = nullptr;           ///< Media Info tab: "Show more controls" only

    // Info
    QLabel* m_size = nullptr;
    QLabel* m_location = nullptr;
    QLabel* m_hashV1 = nullptr;
    QLabel* m_hashV2 = nullptr;
    QLabel* m_privacy = nullptr;
    QLabel* m_origin = nullptr;
    QLabel* m_magnetLabel = nullptr;
    QToolButton* m_copyMagnet = nullptr;
    QTextBrowser* m_comment = nullptr;

    // Activity
    QLabel* m_state = nullptr;
    QLabel* m_progress = nullptr;
    QLabel* m_have = nullptr;
    QLabel* m_availability = nullptr;
    QLabel* m_downloaded = nullptr;
    QLabel* m_uploaded = nullptr;
    QLabel* m_failed = nullptr;
    QLabel* m_ratio = nullptr;
    QPlainTextEdit* m_error = nullptr;
    TorrentPieceGrid* m_grid = nullptr;
    QToolButton* m_gridProgress = nullptr;
    QToolButton* m_gridAvailable = nullptr;
    QLabel* m_added = nullptr;
    QLabel* m_completed = nullptr;
    QLabel* m_lastActivity = nullptr;
    QLabel* m_downloadingTime = nullptr;
    QLabel* m_seedingTime = nullptr;
    QLabel* m_remaining = nullptr;

    // Options
    TorrentOptionsForm* m_optionsForm = nullptr;
    QTimer* m_sendTimer = nullptr;
    /// the user changed an option that has not gone out yet
    bool m_optionsDirty = false;
    /// grid cells of a torrent that has every wanted piece; 0 = still downloading
    int m_seedBuckets = 0;
};

} // namespace eMule
