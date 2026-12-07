#include "pch.h"
#include "dialogs/AddLinksDialog.h"

#include "app/UiState.h"
#include "utils/FileTypeIcons.h"
#include "utils/StringUtils.h"
#include "dialogs/FolderPickerDialog.h"
#include "prefs/Preferences.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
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

void AddLinksDialog::replaceLinksBox(QWidget* w)
{
    if (auto* item = layout()->replaceWidget(m_links, w))
        delete item;
    m_links->hide();
}

void AddLinksDialog::setPackageName(const QString& name)
{
    m_package->setText(name);
}

void AddLinksDialog::setPasswords(const QStringList& passwords)
{
    m_passwords->setPlainText(passwords.join(QLatin1Char('\n')));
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

HosterAddLinksDialog::HosterAddLinksDialog(const QString& title, const QString& linksLabel, IpcClient* ipc,
                                           QWidget* parent)
    : AddLinksDialog(title, linksLabel, tr("The links download under one entry, into a folder of this name"), {},
                     theUiState.hosterAddPaused(), theUiState.hosterAddDir(), ipc, parent)
{
}

void HosterAddLinksDialog::remember(bool paused, const QString& dir)
{
    theUiState.setHosterAddPaused(paused);
    theUiState.setHosterAddDir(dir);
}

// -- HosterContainerLinksDialog ------------------------------------------------

HosterContainerLinksDialog::HosterContainerLinksDialog(const QString& title, const QString& label,
                                                       const QList<Link>& links, const QString& package,
                                                       const QStringList& passwords, bool showPackages,
                                                       IpcClient* ipc, QWidget* parent)
    : HosterAddLinksDialog(title, label, ipc, parent)
{
    m_list = new QListWidget(this);
    for (int i = 0; i < links.size(); ++i) {
        const Link& l = links.at(i);
        QString text = l.name.isEmpty() ? l.url : l.name;
        if (l.size > 0)
            text += QStringLiteral(" (%1)").arg(formatByteSize(l.size));
        if (showPackages && !l.package.isEmpty())
            text = QStringLiteral("[%1] %2").arg(l.package, text);
        auto* row = new QListWidgetItem(fileTypeIconForName(l.name), text, m_list);
        row->setData(Qt::UserRole, i);
        row->setToolTip(l.url);
        row->setCheckState(Qt::Checked);
    }
    replaceLinksBox(m_list);
    setPackageName(package);
    setPasswords(passwords);
    resize(sizeHint().expandedTo(QSize(560, 0)));
}

QList<int> HosterContainerLinksDialog::checkedLinks() const
{
    QList<int> out;
    for (int i = 0; i < m_list->count(); ++i)
        if (m_list->item(i)->checkState() == Qt::Checked)
            out << m_list->item(i)->data(Qt::UserRole).toInt();
    return out;
}

void HosterContainerLinksDialog::done(int result)
{
    if (result == QDialog::Accepted && checkedLinks().isEmpty()) {
        m_list->setFocus();
        QMessageBox::warning(this, windowTitle(), tr("Check at least one link."));
        return;
    }
    HosterAddLinksDialog::done(result);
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
