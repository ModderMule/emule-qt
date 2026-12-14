#pragma once

/// @file SearchDetailDialog.h
/// @brief Detail dialog for a search result, matching MFC's
///        CSearchResultFileDetailSheet (srchybrid/SearchListCtrl.cpp:68-172).
///
/// A search hit has no local file behind it, so unlike FileDetailDialog this
/// sheet is only the Comments page — plus the Metadata page when extended
/// controls are on, exactly as the original decides it, and our Similar Files
/// page (own files with a like name; not in MFC). See
/// docs/eMuleScreensGUI/SearchDetails.png.

#include "CommentsPanel.h"
#include "DetailDialog.h"

#include <QCborMap>

class QTabWidget;

namespace eMule {

class Ed3kFolderFiles;
class IpcClient;

class SearchDetailDialog : public DetailDialog {
    Q_OBJECT

public:
    /// Page indices. Metadata only exists under extended controls, so it is added
    /// first (as in MFC) and Comments shifts accordingly — use pageFor() rather
    /// than assuming a fixed index.
    enum Page { Comments, Metadata, SimilarFiles, Files };   ///< Files: an ed3k folder's row only

    explicit SearchDetailDialog(const QCborMap& details, Page initialPage = Comments,
                                QWidget* parent = nullptr);

    /// Swap to another search result — the Prev/Next walker's entry point.
    void setDetails(const QCborMap& details) override;

    /// The core the Similar Files tab asks (added then, under extended controls).
    void setIpc(IpcClient* ipc);

private:
    void buildPages(const QCborMap& details, Page pageToSelect);
    void addSimilarFilesTab();
    /// An ed3k folder: its files as a tree, read from its manifest when the tab shows.
    void fetchFolderFiles();

    QTabWidget*    m_tabs          = nullptr;
    CommentsPanel* m_commentsPanel = nullptr;
    Page           m_pendingPage   = Comments;
    IpcClient*     m_ipc           = nullptr;
    QWidget*       m_similarPage   = nullptr;
    Ed3kFolderFiles* m_filesPage   = nullptr;
    QString        m_ed3kRoot;
    qint64         m_fileSize      = 0;
    QString        m_fileName;
    QString        m_hash;
};

} // namespace eMule
