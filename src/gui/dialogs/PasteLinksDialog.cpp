#include "pch.h"
#include "dialogs/PasteLinksDialog.h"

#include "app/IpcClient.h"
#include "panels/TransferPanel.h"
#include "utils/Clipboard.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/ScrollMessageBox.h"

#include <QMessageBox>
#include <QPointer>

namespace eMule {

namespace {

PasteTextDialog::Chrome pasteLinksChrome(const QStringList& categories,
                                         PasteTextDialog::NewCategoryFn newCategory)
{
    PasteTextDialog::Chrome chrome{TransferPanel::pasteLinksText(),
                                   QStringLiteral(":/icons/eD2kLinkPaste.ico"),
                                   PasteLinksDialog::tr("eD&2K Links:"),
                                   PasteLinksDialog::tr("Paste one or more ed2k:// links here, one per line..."),
                                   PasteLinksDialog::tr("Download")};
    // without "New..." only when there is a category to pick (MFC hides its tabs then)
    if (categories.size() > 1 || (newCategory && !categories.isEmpty())) {
        chrome.queueCategories = categories;
        chrome.categoryOnly = true;
        chrome.newCategory = std::move(newCategory);
    }
    return chrome;
}

} // namespace

PasteLinksDialog::PasteLinksDialog(IpcClient* ipc, const QStringList& categories,
                                   NewCategoryFn newCategory, QWidget* parent)
    : PasteTextDialog(pasteLinksChrome(categories, std::move(newCategory)), parent)
    , m_ipc(ipc)
{
    // the clipboard's eD2K / ed3k links, if any
    QStringList links;
    for (const QString& candidate : Ed2kLinkImporter::splitLinks(Clipboard::text()))
        if (Ed2kLinkImporter::linkKindsIn(candidate) && !links.contains(candidate))
            links << candidate;
    prefill(links);
}

void PasteLinksDialog::onAccepted()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Not Connected"),
            tr("Not connected to the daemon."));
        return;
    }

    // Manual: this dialog is the confirmation, so no second prompt. Only files that are
    // already downloading or shared are dropped — pasting the link of a completed or
    // cancelled file is how you deliberately re-download it.
    const QPointer<PasteLinksDialog> self(this);
    Ed2kLinkImporter::importLinks(
        text(), m_ipc, this,
        Ed2kLinkImporter::Source::Manual,
        Ed2kLinkImporter::Prompt::Silent,
        [self](const Ed2kLinkImporter::Result& result) {
            if (!self)
                return;

            if (!result.invalid.isEmpty()) {
                ScrollMessageBox::warning(self, tr("Invalid Links"),
                    tr("The following links could not be parsed:\n\n%1")
                        .arg(result.invalid.join(QLatin1Char('\n'))));
                if (!self)
                    return;   // gone while the message was open
            }

            // Skipped links report themselves — the importer logs each one and, for a single
            // pasted link, shows the "you already have it" box. A summary here on top of that
            // would make this dialog behave differently from the Transfers context menu.
            // A configuration link closes this too: it starts no download, but the
            // dialog has done its job and leaving it open behind the confirmation
            // box reads as though the paste failed.
            // BitTorrent magnets went to the Torrents tab: done here too.
            // if (result.added > 0 || result.httpCacheConfigs > 0 || result.torrentLinks > 0)
            // if (result.added > 0 || result.httpCacheConfigs > 0 || result.torrentLinks > 0 || result.ed3kPassLinks > 0)
            if (result.added > 0 || result.httpCacheConfigs > 0 || result.torrentLinks > 0 || result.ed3kPassLinks > 0
                || result.ed3kLinks > 0 || result.hosterContainers > 0)
                self->accept();
        },
        {}, queueCategory());
}

} // namespace eMule
