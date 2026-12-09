#include "pch.h"
/// @file SearchDetailDialog.cpp
/// @brief Search-result detail dialog — see SearchDetailDialog.h.

#include "SearchDetailDialog.h"

#include "MetadataPage.h"
#include "SimilarFilesPanel.h"
#include "prefs/Preferences.h"
#include "app/SkinIcons.h"

#include <QTabWidget>

namespace eMule {

// ── construction ───────────────────────────────────────────────────────

SearchDetailDialog::SearchDetailDialog(const QCborMap& details, Page initialPage,
                                       QWidget* parent)
    : DetailDialog(parent)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setDesignedSize(QSize(520, 320), QSize(640, 380));

    m_pendingPage = initialPage;
    SearchDetailDialog::setDetails(details);   // no virtual dispatch from a ctor
}

// ── re-target ──────────────────────────────────────────────────────────

void SearchDetailDialog::setDetails(const QCborMap& details)
{
    // Remember the page by identity, not index: the Metadata page can come and go
    // if the extended-controls pref is toggled while the dialog is open.
    Page keepPage = m_pendingPage;
    if (m_tabs) {
        const QWidget* current = m_tabs->currentWidget();
        keepPage = current == m_commentsPanel ? Comments
                 : (current && current == m_similarPage) ? SimilarFiles : Metadata;
    }

    m_commentsPanel = nullptr;
    m_similarPage = nullptr;
    delete m_tabs;
    m_tabs = nullptr;

    m_fileName = details.value(QLatin1StringView("fileName")).toString();
    m_hash = details.value(QLatin1StringView("hash")).toString();
    setSubjectKey(m_hash);
    setWindowTitle(tr("Details: %1")
        .arg(details.value(QLatin1StringView("fileName")).toString()));

    buildPages(details, keepPage);
}

void SearchDetailDialog::setIpc(IpcClient* ipc)
{
    m_ipc = ipc;
    addSimilarFilesTab();   // the first build ran before the core was known
}

// ── private helpers ────────────────────────────────────────────────────

void SearchDetailDialog::buildPages(const QCborMap& details, Page pageToSelect)
{
    m_tabs = new QTabWidget;
    const bool useIcons = thePrefs.useOriginalIcons();

    // MFC adds Metadata first and only under extended controls
    // (srchybrid/SearchListCtrl.cpp:121-124).
    QWidget* metadataPage = nullptr;
    if (thePrefs.showExtControls()) {
        metadataPage = createMetadataPage(details, QStringLiteral("searchDetailTags"));
        if (useIcons)
            m_tabs->addTab(metadataPage, skinIcon(QStringLiteral(":/icons/MetaData.ico")), tr("Metadata"));
        else
            m_tabs->addTab(metadataPage, tr("Metadata"));
    }

    m_commentsPanel = new CommentsPanel(QStringLiteral("searchDetailComments"));
    connect(m_commentsPanel, &CommentsPanel::searchKadNotes,
            this, &DetailDialog::searchKadNotes);
    connect(m_commentsPanel, &CommentsPanel::commentFilterChanged,
            this, &DetailDialog::commentFilterChanged);
    m_commentsPanel->setDetails(details);

    if (useIcons)
        m_tabs->addTab(m_commentsPanel, skinIcon(QStringLiteral(":/icons/FileComments.ico")), tr("Comments"));
    else
        m_tabs->addTab(m_commentsPanel, tr("Comments"));

    addSimilarFilesTab();

    QWidget* target = (pageToSelect == Metadata && metadataPage) ? metadataPage
                    : (pageToSelect == SimilarFiles && m_similarPage) ? m_similarPage
                                                                       : m_commentsPanel;
    m_tabs->setCurrentWidget(target);
    contentLayout()->addWidget(m_tabs);

    fitToContent();
}

void SearchDetailDialog::addSimilarFilesTab()
{
    if (!m_tabs || m_similarPage)
        return;
    const int before = m_tabs->count();
    // a search hit is not ours: a file with its hash shows at 100 %
    SimilarFilesPanel::addTo(m_tabs, m_ipc, m_fileName, m_hash, false);
    if (m_tabs->count() > before)
        m_similarPage = m_tabs->widget(before);
}

} // namespace eMule
