#include "pch.h"
/// @file LinkPage.cpp
/// @brief Link page of File Details and the ed3k Links window — implementation.

#include "dialogs/LinkPage.h"

#include "app/IpcClient.h"
#include "dialogs/FileDetailDialog.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "utils/Clipboard.h"
#include "utils/WebShareLink.h"

#include <QCborArray>
#include <QCborMap>
#include <QCheckBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QPointer>
#include <QPushButton>
#include <QTextEdit>
#include <QVBoxLayout>

namespace eMule {

// ── LinkPage ───────────────────────────────────────────────────────────
// strings in FileDetailDialog's context: the ED2K Link tab had them first

LinkPage::LinkPage(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);

    m_edit = new QTextEdit;
    m_edit->setReadOnly(true);
    m_edit->setFont(QFont(QStringLiteral("monospace")));
    layout->addWidget(m_edit, 1);

    m_group = new QGroupBox(FileDetailDialog::tr("Link Options"));
    m_groupLayout = new QVBoxLayout(m_group);
    // parented at once: setVisible() on a parentless box opens it as a window for a moment
    m_webLink = new QCheckBox(FileDetailDialog::tr("Web Link (https)"), m_group);
    m_webLink->setToolTip(FileDetailDialog::tr("Wrap the link in an emule-qt.org web address that opens in any "
                                               "browser or chat app. The link stays after the '#' and is never "
                                               "sent to the web server."));
    m_groupLayout->addWidget(m_webLink);
    layout->addWidget(m_group);
    connect(m_webLink, &QCheckBox::toggled, this, [this] { showLink(); });

    auto* buttons = new QHBoxLayout;
    buttons->addStretch();
    auto* copy = new QPushButton(FileDetailDialog::tr("Copy to Clipboard"));
    connect(copy, &QPushButton::clicked, this, [this] { Clipboard::setText(m_edit->toPlainText()); });
    buttons->addWidget(copy);
    layout->addLayout(buttons);
}

void LinkPage::setLinkText(const QString& text)
{
    m_text = text;
    showLink();
}

QCheckBox* LinkPage::addOption(const QString& text, const QString& tip)
{
    auto* box = new QCheckBox(text, m_group);
    box->setToolTip(tip);
    m_groupLayout->insertWidget(m_groupLayout->indexOf(m_webLink), box);
    return box;
}

// ── Ed3kLinkPage ───────────────────────────────────────────────────────

Ed3kLinkPage::Ed3kLinkPage(QList<File> files, QWidget* parent)
    : LinkPage(parent)
    , m_files(std::move(files))
{
    edit()->setPlaceholderText(FileDetailDialog::tr("No ed3k link yet: the file is not hashed for ed3k."));
    // ed2k= only where the key is an MD4; the core leaves it out of an ed3k-only file's link
    m_chkEd2k = addOption(FileDetailDialog::tr("Include eD2K Hash"),
                          FileDetailDialog::tr("Add the eD2K hash, so clients can also find the file on eD2K"));
    m_chkEd2k->setChecked(true);
    m_chkEd2k->setEnabled(std::ranges::any_of(m_files, [](const File& f) { return f.hash.size() == 32; }));
    m_chkHtml = addOption(FileDetailDialog::tr("HTML Format"));
    connect(m_chkEd2k, &QCheckBox::toggled, this, [this] { refresh(); });
    connect(m_chkHtml, &QCheckBox::toggled, this, [this] { refresh(); });
}

void Ed3kLinkPage::setFallback(const QString& text)
{
    if (linkText().isEmpty())
        setLinkText(text);
}

void Ed3kLinkPage::setIpc(IpcClient* ipc)
{
    m_ipc = ipc;
    refresh();
}

void Ed3kLinkPage::request(IpcClient* ipc, QObject* owner, const QList<File>& files, bool ed2k,
                           std::function<void(const QStringList&)> apply)
{
    if (!ipc || !ipc->isConnected() || files.isEmpty())
        return;
    QCborArray items;
    for (const File& f : files.mid(0, Ipc::MaxEd2kLinkBatch))
        items.append(QCborMap{{QStringLiteral("h"), f.hash}, {QStringLiteral("n"), f.name}, {QStringLiteral("s"), f.size}});
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetEd3kFileLinks);
    req.append(items);
    req.append(QCborMap{{QStringLiteral("ed2k"), ed2k}});
    ipc->sendRequest(std::move(req), [owner = QPointer(owner), apply = std::move(apply)](const Ipc::IpcMessage& resp) {
        if (!owner || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;
        QStringList links;
        for (const auto& v : resp.fieldMap(1).value(QStringLiteral("links")).toArray())
            links << v.toString();
        apply(links);
    });
}

QString Ed3kLinkPage::html(const QList<File>& files, const QStringList& links)
{
    QStringList out;
    for (qsizetype i = 0; i < links.size(); ++i) {
        if (links[i].isEmpty())
            continue;
        const QString name = i < files.size() && !files[i].name.isEmpty() ? files[i].name : links[i];
        // href as is, as the core writes eD2K's: the web wrap reads it back
        out << QStringLiteral("<a href=\"%1\">%2</a>").arg(links[i], name.toHtmlEscaped());
    }
    return out.join(QLatin1Char('\n'));
}

void Ed3kLinkPage::refresh()
{
    const int generation = ++m_generation;
    const bool html = m_chkHtml->isChecked();
    request(m_ipc, this, m_files, m_chkEd2k->isChecked(), [this, generation, html](const QStringList& links) {
        if (generation != m_generation)
            return;
        QStringList plain = links;
        plain.removeAll(QString());
        if (plain.isEmpty())
            return;   // no root known: keep what is shown (the details' link, or the placeholder)
        setLinkText(html ? Ed3kLinkPage::html(m_files, links) : plain.join(QLatin1Char('\n')));
    });
}

// ── private ────────────────────────────────────────────────────────────

void LinkPage::showLink()
{
    m_edit->setPlainText(m_webLink->isChecked() ? WebShareLink::wrapText(m_text) : m_text);
}

} // namespace eMule
