#include "pch.h"
#include "dialogs/AddLinksDialog.h"

#include "app/UiState.h"
#include "dialogs/FolderPickerDialog.h"
#include "prefs/Preferences.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStyle>
#include <QVBoxLayout>

namespace eMule {

AddLinksDialog::AddLinksDialog(const QString& title, const QString& linksLabel, const QString& packageTip,
                               const QStringList& prefill, bool paused, const QString& dir, IpcClient* ipc,
                               QWidget* parent)
    : FitDialog(parent)
    , m_ipc(ipc)
{
    setWindowTitle(title);
    auto* layout = new QVBoxLayout(this);
    layout->addWidget(new QLabel(linksLabel, this));
    m_links = new QPlainTextEdit(prefill.join(QLatin1Char('\n')), this);
    m_links->selectAll();
    layout->addWidget(m_links);

    // optional: the links download as one package, into a folder of that name
    auto* packageRow = new QHBoxLayout;
    packageRow->addWidget(new QLabel(tr("Package Name:"), this));
    m_package = new QLineEdit(this);
    m_package->setPlaceholderText(tr("optional"));
    m_package->setToolTip(packageTip);
    packageRow->addWidget(m_package, 1);
    layout->addLayout(packageRow);

    layout->addWidget(new QLabel(tr("Archive passwords (one per line, optional):"), this));
    m_passwords = new QPlainTextEdit(this);
    m_passwords->setMaximumHeight(60);
    layout->addWidget(m_passwords);

    // optional: another folder than incoming; shared from there once done
    auto* dirRow = new QHBoxLayout;
    dirRow->addWidget(new QLabel(tr("Download to:"), this));
    m_dir = new QLineEdit(dir, this);
    m_dir->setPlaceholderText(thePrefs.incomingDir());
    m_dir->setToolTip(tr("The files are saved in this folder and shared from there. Empty: the incoming folder"));
    dirRow->addWidget(m_dir, 1);
    auto* browse = new QPushButton(this);
    browse->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    browse->setToolTip(tr("Choose a folder"));
    connect(browse, &QPushButton::clicked, this, &AddLinksDialog::browseDir);
    dirRow->addWidget(browse);
    layout->addLayout(dirRow);

    m_options = new QVBoxLayout;
    m_options->setContentsMargins(0, 0, 0, 0);
    layout->addLayout(m_options);
    m_paused = new QCheckBox(tr("Add paused"), this);
    m_paused->setToolTip(tr("The downloads wait until you resume them"));
    m_paused->setChecked(paused);
    layout->addWidget(m_paused);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    resize(sizeHint().expandedTo(QSize(560, 0)));
}

QStringList AddLinksDialog::links() const
{
    return nonEmptyLines(m_links->toPlainText());
}

QString AddLinksDialog::linksText() const
{
    return m_links->toPlainText();
}

QString AddLinksDialog::packageName() const
{
    return m_package->text().trimmed();
}

QStringList AddLinksDialog::passwords() const
{
    return nonEmptyLines(m_passwords->toPlainText());
}

bool AddLinksDialog::addPaused() const
{
    return m_paused->isChecked();
}

QString AddLinksDialog::downloadDir() const
{
    return QDir::fromNativeSeparators(m_dir->text().trimmed());
}

void AddLinksDialog::done(int result)
{
    if (result == QDialog::Accepted) {
        // a folder the core cannot take: it would quietly use incoming
        if (const QString d = downloadDir(); !d.isEmpty() && !QDir::isAbsolutePath(d)) {
            m_dir->setFocus();
            m_dir->selectAll();
            QMessageBox::warning(this, windowTitle(), tr("Give the full path of the download folder."));
            return;
        }
        remember(addPaused(), downloadDir());
    }
    FitDialog::done(result);
}

void AddLinksDialog::addOption(QWidget* w)
{
    m_options->addWidget(w);
}

void AddLinksDialog::browseDir()
{
    const QString start = downloadDir().isEmpty() ? thePrefs.incomingDir() : downloadDir();
    if (const QString d = FolderPickerDialog::getExistingDirectory(this, m_ipc, tr("Download to"), start); !d.isEmpty())
        m_dir->setText(QDir::toNativeSeparators(d));
}

QStringList AddLinksDialog::nonEmptyLines(const QString& text)
{
    QStringList out;
    for (const QString& l : text.split(QLatin1Char('\n')))
        if (const QString t = l.trimmed(); !t.isEmpty())
            out << t;
    return out;
}

// -- HosterAddLinksDialog ------------------------------------------------------

HosterAddLinksDialog::HosterAddLinksDialog(const QStringList& prefill, IpcClient* ipc, QWidget* parent)
    : AddLinksDialog(tr("Add hoster links"), tr("Links to files at hosters, one per line:"),
                     tr("The links download under one entry, into a folder of this name"), prefill,
                     theUiState.hosterAddPaused(), theUiState.hosterAddDir(), ipc, parent)
{
}

void HosterAddLinksDialog::remember(bool paused, const QString& dir)
{
    theUiState.setHosterAddPaused(paused);
    theUiState.setHosterAddDir(dir);
}

// -- GrabberAddLinksDialog -----------------------------------------------------

GrabberAddLinksDialog::GrabberAddLinksDialog(const QStringList& prefill, bool canDeepCrawl, IpcClient* ipc,
                                             QWidget* parent)
    : AddLinksDialog(tr("Add links to the Link Grabber"), tr("Links, or text with links in it:"),
                     tr("All links found go into one package of this name"), prefill,
                     theUiState.grabberAddPaused(), theUiState.grabberAddDir(), ipc, parent)
    , m_canDeep(canDeepCrawl)
{
    m_deep = new QCheckBox(tr("Deep crawl: look for hoster links on the pages too"), this);
    m_deep->setToolTip(tr("A link no plugin knows is loaded as a web page, and every hoster link on it is "
                          "added. Takes longer."));
    m_deep->setVisible(canDeepCrawl);
    addOption(m_deep);
}

bool GrabberAddLinksDialog::deepCrawl() const
{
    return m_canDeep && m_deep->isChecked();
}

void GrabberAddLinksDialog::remember(bool paused, const QString& dir)
{
    theUiState.setGrabberAddPaused(paused);
    theUiState.setGrabberAddDir(dir);
}

} // namespace eMule
