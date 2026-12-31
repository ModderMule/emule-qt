#include "pch.h"
/// @file AutomationPage.cpp
/// @brief Options > Advanced > Automation — implementation.

#include "dialogs/AutomationPage.h"

#include "IpcMessage.h"
#include "utils/CompletionCommand.h"
#include "utils/FileDialogs.h"

#include <QCheckBox>
#include <QDir>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace eMule {

AutomationPage::AutomationPage(bool localCore, QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);

    m_group = new QGroupBox(tr("Run a program when a download completes"), this);
    m_group->setCheckable(true);
    m_group->setChecked(false);
    auto* groupLayout = new QVBoxLayout(m_group);

    auto* row = new QHBoxLayout;
    m_commandEdit = new QLineEdit(m_group);
    m_commandEdit->setMaxLength(4096);
    m_commandEdit->setPlaceholderText(QStringLiteral("/path/to/script.sh \"%P\" \"%N\" \"%F\""));
    row->addWidget(m_commandEdit, 1);
    m_browseButton = new QPushButton(tr("Browse..."), m_group);
    m_browseButton->setVisible(localCore);   // a remote core has other files
    row->addWidget(m_browseButton);
    groupLayout->addLayout(row);

    auto* hint = new QLabel(tr("The program runs on the computer the core runs on, with the core's rights. Put "
                               "placeholders in quotation marks, names may contain spaces."), m_group);
    hint->setWordWrap(true);
    groupLayout->addWidget(hint);

    groupLayout->addWidget(new QLabel(tr("Run it for downloads from:"), m_group));
    auto* nets = new QHBoxLayout;
    using D = CompletedDownload;
    for (const auto& [text, bit] : {std::pair{QStringLiteral("eD2K"), D::Ed2k}, {QStringLiteral("ed3k"), D::Ed3k},
                                    {QStringLiteral("BitTorrent"), D::Torrent}, {QStringLiteral("Usenet"), D::Usenet},
                                    {tr("Hoster"), D::Hoster}}) {
        auto* box = new QCheckBox(text, m_group);
        box->setChecked(true);
        connect(box, &QCheckBox::toggled, this, &AutomationPage::changed);
        nets->addWidget(box);
        m_networks.emplace_back(box, int(bit));
    }
    nets->addStretch();
    groupLayout->addLayout(nets);
    layout->addWidget(m_group);

    auto* help = new QGroupBox(tr("Placeholders"), this);
    auto* grid = new QGridLayout(help);
    const std::pair<const char*, QString> rows[] = {
        {"%N", tr("Name")},
        {"%P", tr("Network: %1").arg(QStringLiteral("ed2k, ed3k, bittorrent, usenet, hoster"))},
        {"%L", tr("Category")},
        {"%F", tr("Path of the file, or of the folder if there are several files")},
        {"%R", tr("Path of the folder if there are several files, else empty")},
        {"%D", tr("Folder it was saved to")},
        {"%C", tr("Number of files")},
        {"%Z", tr("Size in bytes")},
        {"%K", tr("ID: file hash, torrent ID or queue ID")},
        {"%T", tr("Current tracker (BitTorrent) or host (hoster)")},
        {"%I", tr("Info hash v1 (BitTorrent), \"-\" if there is none")},
        {"%J", tr("Info hash v2 (BitTorrent), \"-\" if there is none")},
        {"%M", tr("Comment (BitTorrent)")},
    };
    int line = 0;
    for (const auto& [key, text] : rows) {
        auto* name = new QLabel(QString::fromLatin1(key), help);
        name->setTextInteractionFlags(Qt::TextSelectableByMouse);
        auto* label = new QLabel(text, help);
        label->setWordWrap(true);
        grid->addWidget(name, line, 0, Qt::AlignTop);
        grid->addWidget(label, line, 1);
        ++line;
    }
    grid->setColumnStretch(1, 1);
    layout->addWidget(help);
    layout->addStretch();

    connect(m_group, &QGroupBox::toggled, this, &AutomationPage::changed);
    connect(m_commandEdit, &QLineEdit::textChanged, this, &AutomationPage::changed);
    connect(m_browseButton, &QPushButton::clicked, this, &AutomationPage::browse);
}

void AutomationPage::load(const QCborMap& prefs)
{
    const QSignalBlocker blocker(this);
    m_group->setChecked(prefs.value(QLatin1StringView("completionCommandEnabled")).toBool());
    m_commandEdit->setText(prefs.value(QLatin1StringView("completionCommand")).toString());
    const auto networks = prefs.value(QLatin1StringView("completionCommandNetworks")).toInteger(CompletedDownload::AllNetworks);
    for (const auto& [box, bit] : m_networks)
        box->setChecked((networks & bit) != 0);
}

void AutomationPage::appendTo(Ipc::IpcMessage& req) const
{
    qint64 networks = 0;
    for (const auto& [box, bit] : m_networks)
        if (box->isChecked())
            networks |= bit;
    req.append(QStringLiteral("completionCommandEnabled"));
    req.append(m_group->isChecked());
    req.append(QStringLiteral("completionCommand"));
    req.append(m_commandEdit->text().trimmed());
    req.append(QStringLiteral("completionCommandNetworks"));
    req.append(networks);
}

void AutomationPage::browse()
{
    const QString path = FileDialogs::openFile(
        this, QStringLiteral("completionProgram"), tr("Select Program or Script"));
    if (path.isEmpty())
        return;
    // the program changes, its arguments stay
    QString rest = QStringLiteral(" \"%F\"");
    if (const QString old = m_commandEdit->text().trimmed(); !old.isEmpty()) {
        const qsizetype end = old.startsWith(u'"') ? old.indexOf(u'"', 1) + 1 : old.indexOf(u' ');
        rest = end > 0 ? old.mid(end) : QString();
    }
    m_commandEdit->setText(u'"' + QDir::toNativeSeparators(path) + u'"' + rest);
}

} // namespace eMule
