#include "pch.h"
/// @file Ed3kLinkMenu.cpp
/// @brief "Copy ed3k Links" / "ed3k Links..." — implementation.

#include "utils/Ed3kLinkMenu.h"

#include "app/IpcClient.h"
#include "dialogs/RememberedSizeDialog.h"
#include "prefs/Preferences.h"
#include "utils/Clipboard.h"
#include "utils/DialogSizing.h"
#include "utils/MenuUtils.h"

#include <QAction>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QMenu>
#include <QPointer>
#include <QVBoxLayout>

#include <functional>
#include <memory>

namespace eMule::Ed3kLinkMenu {

namespace {

/// the translation context (lupdate reads Q_DECLARE_TR_FUNCTIONS)
struct Words {
    Q_DECLARE_TR_FUNCTIONS(Ed3kLinkMenu)
};

/// Own size key: one class, not every plain RememberedSizeDialog
class LinksDialog : public RememberedSizeDialog {
public:
    using RememberedSizeDialog::RememberedSizeDialog;

protected:
    [[nodiscard]] QString sizeKey() const override { return QStringLiteral("Ed3kLinksDialog"); }
};

/// The ed3k Link page alone (Search has no File Details), with the links already asked
void showDialog(QWidget* parent, IpcClient* ipc, const QList<File>& files, const QStringList& links)
{
    auto* dlg = new LinksDialog(parent);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(Words::tr("ed3k Links"));
    auto* layout = new QVBoxLayout(dlg);
    auto* page = new Ed3kLinkPage(files, dlg);
    page->setFallback(links.join(QLatin1Char('\n')));
    page->setIpc(ipc);
    layout->addWidget(page);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dlg);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::reject);
    layout->addWidget(buttons);
    DialogSizing::applySize(dlg, QSize(420, 260), QSize(640, 340));
    dlg->show();
}

} // namespace

QString copyText()
{
    return Words::tr("Copy ed3k Links");
}

QString showText()
{
    return Words::tr("ed3k Links...");
}

void addActions(QMenu* menu, QWidget* parent, IpcClient* ipc, const QList<File>& files,
                std::function<void()> showDetails)
{
    if (!thePrefs.ed3kEnabled())
        return;
    // grey until the core says a selected file has a root; the links asked once, on open
    auto links = std::make_shared<QStringList>();
    QPointer<QAction> copy = menu->addAction(menuIcon("Ed3k.ico"), copyText(), parent, [links] {
        Clipboard::setText(links->join(QLatin1Char('\n')));
    });
    QPointer<QAction> show = menu->addAction(menuIcon("Ed3k.ico"), showText(), parent,
                                             [parent, ipc, files, links, showDetails = std::move(showDetails)] {
        if (showDetails)
            showDetails();
        else
            showDialog(parent, ipc, files, *links);
    });
    copy->setEnabled(false);
    show->setEnabled(false);
    if (files.isEmpty() || !ipc || !ipc->isConnected())
        return;
    Ed3kLinkPage::request(ipc, parent, files, true, [links, copy, show](QStringList got) {
        got.removeAll(QString());
        *links = got;
        for (const QPointer<QAction>& act : {copy, show})
            if (act)
                act->setEnabled(!got.isEmpty());
    });
}

} // namespace eMule::Ed3kLinkMenu
