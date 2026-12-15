#pragma once

/// @file FileDetailDialog.h
/// @brief Tabbed file-detail dialog (General / File Names / Comments / Media Info
///        / Metadata / ED2K Link / ed3k Link / Archive Preview).

#include "CommentsPanel.h"
#include "DetailDialog.h"

#include <QCborMap>
#include <QPointer>

class QCheckBox;
class QLabel;
class QTabWidget;
class QLineEdit;
class QTreeWidget;

namespace eMule {

class ArchiveContentsView;
class ArchivePreviewLoader;
class Ed3kLinkPage;
class IpcClient;
class LinkPage;
class FileDetailDialog;

/// Wire a dialog's requestEd2kLink() to the daemon's GetEd2kLink request, so every
/// panel that opens the dialog shares one implementation of that exchange.
/// A stale reply (the user toggled another box meanwhile) is discarded.
void connectEd2kLinkRequests(FileDetailDialog* dialog, IpcClient* ipc);

/// Refresh the General page of a download sheet every 5 s, as MFC's
/// CFileDetailDialogInfo does: GetDownloadDetails with generalOnly, for the one file on
/// display (follows the walker) or for each of @p hashes, merged.
void connectDownloadDetailsRefresh(FileDetailDialog* dialog, IpcClient* ipc,
                                   const QStringList& hashes);

/// Tabbed property dialog for a download file, matching the original MFC
/// FileDetailDialog. Shows General info, Source File Names, Comments,
/// Media Info, Metadata (ED2K tags), ED2K Link, and Archive Preview.
class FileDetailDialog : public DetailDialog {
    Q_OBJECT

public:
    /// Tab indices matching the original MFC property sheet order. Ed3kLink (no MFC page) sits
    /// after Ed2kLink while ed3k is on: a page to open, not an index.
    enum Tab {
        General = 0, FileNames = 1, Comments = 2,
        MediaInfo = 3, Metadata = 4, Ed2kLink = 5, ArchivePreview = 6, Ed3kLink = 7
    };

    /// Construct from a CBOR details map (as returned by GetDownloadDetails).
    /// @param details  Full CBOR map with extended download details.
    /// @param initialTab  Which tab to show initially.
    explicit FileDetailDialog(const QCborMap& details,
                              Tab initialTab = General,
                              QWidget* parent = nullptr);

    /// Several files in one sheet, as MFC's CFileDetailDialog for a multi-selection:
    /// General with sums and "-" for what differs, all comments, merged media info and
    /// one link per file. No File Names / Metadata / Archive pages, no walker.
    /// One file gives the ordinary dialog.
    explicit FileDetailDialog(const QList<QCborMap>& files, Tab initialTab = General,
                              QWidget* parent = nullptr);

    /// Clear the Comments page's pending-changes state once the daemon has answered.
    /// A no-op on a file the user cannot comment, where the page is the read-only one.
    void commentApplied(bool ok) override;

    /// Swap the dialog to a different file — the Prev/Next walker's entry point.
    /// Rebuilds every tab (MFC's ChangedData()), because the Archive Preview tab
    /// comes and goes with the file type, and keeps the user on the tab they were
    /// reading. Distinct from applyDetails(), which is the cheap partial refresh.
    void setDetails(const QCborMap& details) override;

    /// The core for the Archive tab of an ed3k download (LookupArchiveContents by root) and
    /// the ed3k Link tab (GetEd3kFileLinks).
    void setIpc(IpcClient* ipc);

signals:
    /// Ask the owning panel to fetch a link with this exact flag combination. The
    /// daemon builds it — the four pre-generated variants in the details map cannot
    /// express combinations such as "hashset + hostname".
    void requestEd2kLink(const QString& fileHash, bool hashset, bool sourceHint, bool html,
                         bool mediaInfo);

public slots:
    /// Re-populate only the tabs a Kad notes result can change (File Names +
    /// Comments), rather than rebuilding the whole sheet: a full rebuild would
    /// restart the archive scan and throw away the trees' scroll position.
    void applyDetails(const QCborMap& details) override;

    /// Timer refresh: the General page's values, while it is the page on display.
    /// Copied into the shown labels; the page is rebuilt only when its rows changed.
    void refreshLive(const QCborMap& details) override;

    /// Show a link built by the daemon in response to requestEd2kLink().
    /// @param sourceHintAvailable  whether we have anything to advertise as a source.
    void applyEd2kLink(const QString& link, bool sourceHintAvailable);

private:
    void buildTabs(const QCborMap& details, int tabToSelect);
    /// An ed3k download: General, Comments (NOTE records), Media Info, ed3k Link, and for an
    /// archive Archive (contents from ed3k) and Archive Preview.
    void buildEd3kTabs(const QCborMap& details, int tabToSelect);
    /// ed3k Link of @p files: ed3k downloads by their root, eD2K files by their MD4
    QWidget* createEd3kLinkTab(const QList<QCborMap>& files);
    /// eD2K files get an ed3k Link tab while ed3k is on (or for an ed3k-only file)
    [[nodiscard]] static bool wantsEd3kLink(const QList<QCborMap>& files);
    /// Hooks the Archive tab up to the core once both exist.
    void attachArchive();
    void buildMultiTabs(const QList<QCborMap>& files, Tab tabToSelect);
    /// Similar Files, last tab: downloads only, under "Show more controls", with a core.
    void addSimilarFilesTab();

    QWidget* createGeneralTab(const QCborMap& details);
    QWidget* createDownloadGeneralTab(const QCborMap& details);
    QWidget* createFileNamesTab(const QCborMap& details);
    QWidget* createCommentsTab(const QCborMap& details);
    QWidget* createMediaInfoTab(const QCborMap& details);
    QWidget* createMetadataTab(const QCborMap& details);
    QWidget* createEd2kLinkTab(const QCborMap& details);
    QWidget* createArchivePreviewTab(const QCborMap& details);

    void updateEd2kLinkDisplay();

    // Fill the dynamic tab from a details map (used at build time and on refresh).
    void populateFileNames(const QCborMap& details);

    QTabWidget* m_tabs = nullptr;
    int         m_pendingTab = General;   ///< requested tab, until m_tabs exists
    bool        m_tabIsEnum = true;       ///< the first build: the tab is a Tab, not an index
    int         m_archiveFound = -2;      ///< ed3k Archive tab's lookup: listed, -1 failed, -2 not yet
    QWidget*    m_ed3kMeta = nullptr;     ///< ed3k Metadata tab: its page rebuilt per details
    bool        m_ed3kKadAsked = false;   ///< ed3k: Search Kad sent for this file (names/tags tab opened)
    QString     m_similarName;            ///< Similar Files subject, empty: no such tab
    QString     m_similarHash;
    bool        m_similarAdded = false;

    // ed3k Archive tab
    IpcClient*           m_ipc = nullptr;
    QPointer<ArchivePreviewLoader> m_archiveLoader;   ///< goes with its tab
    ArchiveContentsView* m_archive = nullptr;
    QCborMap             m_archivePayload;
    QString              m_archiveFolder;

    // Dynamic-tab widgets, repopulated by applyDetails().
    QTreeWidget*   m_fileNamesTree      = nullptr;
    QLabel*        m_fileNamesEmptyLabel = nullptr;
    QLineEdit*     m_fileNameEdit       = nullptr;   ///< the name to rename to
    CommentsPanel* m_commentsPanel      = nullptr;

    // ED2K Link tab state
    LinkPage*  m_ed2kPage       = nullptr;
    QCheckBox* m_chkHashset     = nullptr;
    QCheckBox* m_chkHostname    = nullptr;
    QCheckBox* m_chkHtml        = nullptr;
    QCheckBox* m_chkMediaInfo   = nullptr;   ///< advanced mode, with HTML only
    QString    m_ed2kLink;          ///< plain variant, shown until a request returns
    QString    m_fileHash;
    Ed3kLinkPage* m_ed3kPage    = nullptr;   ///< ed3k Link tab, asks the core once it is known
};

} // namespace eMule
