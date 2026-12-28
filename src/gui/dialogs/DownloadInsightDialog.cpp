#include "pch.h"
/// @file DownloadInsightDialog.cpp
/// @brief "Why Is This Slow?" — implementation.

#include "dialogs/DownloadInsightDialog.h"

#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "controls/DownloadInfoRows.h"
#include "utils/SlowReasonText.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Column { ColName, ColSources, ColSpeed, ColReceived, ColStatus, ColCount };

} // namespace

DownloadInsightDialog::DownloadInsightDialog(IpcClient* ipc, const QString& key, const QString& name, QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_ipc(ipc)
    , m_key(key)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName(QStringLiteral("DownloadInsightDialog"));
    setWindowTitle(tr("Why Is This Slow?"));
    setWindowIcon(skinIcon(QStringLiteral(":/icons/FileInfo.ico")));

    auto* title = new QLabel(name, this);
    title->setTextFormat(Qt::PlainText);
    title->setWordWrap(true);
    QFont bold = title->font();
    bold.setBold(true);
    title->setFont(bold);

    m_reasons = new QLabel(this);
    m_reasons->setTextFormat(Qt::PlainText);
    m_reasons->setWordWrap(true);
    m_reasons->setTextInteractionFlags(Qt::TextSelectableByMouse);

    m_portHint = new QWidget(this);
    m_portHintText = new QLabel(m_portHint);
    m_portHintText->setTextFormat(Qt::PlainText);
    m_portHintText->setWordWrap(true);
    auto* portsButton = new QPushButton(tr("Open Connection Settings"), m_portHint);
    portsButton->setAutoDefault(false);
    connect(portsButton, &QPushButton::clicked, this, &DownloadInsightDialog::connectionOptionsRequested);
    auto* hintRow = new QHBoxLayout(m_portHint);
    hintRow->setContentsMargins({});
    hintRow->addWidget(m_portHintText, 1);
    hintRow->addWidget(portsButton);
    m_portHint->hide();

    m_rows = new QTreeWidget(this);
    m_rows->setRootIsDecorated(false);
    m_rows->setColumnCount(ColCount);
    m_rows->setHeaderLabels({tr("Network"), tr("Sources"), tr("Speed"), tr("Received"), tr("Status")});
    m_rows->header()->resizeSection(ColName, 190);
    m_rows->header()->resizeSection(ColSources, 65);
    m_rows->header()->resizeSection(ColSpeed, 80);
    m_rows->header()->resizeSection(ColReceived, 80);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);

    auto* box = new QVBoxLayout(this);
    box->addWidget(title);
    box->addWidget(m_reasons);
    box->addWidget(m_portHint);
    box->addWidget(m_rows, 1);
    box->addWidget(buttons);
    resize(620, 340);

    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &DownloadInsightDialog::refresh);
    timer->start(3000);
    refresh();
}

void DownloadInsightDialog::setInsight(const QCborMap& insight)
{
    QStringList lines;
    for (const auto& v : insight.value(QStringLiteral("reasons")).toArray()) {
        const QCborArray r = v.toArray();
        const QString text = slowReasonText({SlowReason(int(r.at(0).toInteger())), r.at(1).toInteger(), r.at(2).toInteger()});
        if (!text.isEmpty())
            lines << QStringLiteral("• ") + text;
    }
    m_reasons->setText(lines.isEmpty() ? tr("It is complete.") : lines.join(u'\n'));
    setPortHint(int(insight.value(QStringLiteral("firewalled")).toInteger()));

    m_rows->clear();
    for (const auto& v : insight.value(QStringLiteral("rows")).toArray()) {
        const auto row = downloadInfoRow(v.toMap());
        if (!row)
            continue;
        auto* item = new QTreeWidgetItem(m_rows);
        item->setText(ColName, row->userName);
        item->setIcon(ColName, sourceInfoIcon(*row));
        item->setText(ColSources, row->software);
        item->setText(ColSpeed, row->datarate > 0 ? formatByteRate(row->datarate) : QString());
        item->setText(ColReceived, row->fileDown > 0 ? formatByteSize(row->fileDown) : QString());
        item->setText(ColStatus, row->infoStatus);
        for (int c = 0; c < ColCount; ++c)
            item->setToolTip(c, row->infoTip);
    }
}

void DownloadInsightDialog::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GetDownloadInsight);
    req.append(m_key);
    m_ipc->sendPoll(this, std::move(req), [this](const IpcMessage& resp) {
        if (resp.type() == IpcMsgType::Result && resp.fieldBool(0))
            setInsight(resp.fieldMap(1));
        else if (resp.type() == IpcMsgType::Error && resp.fieldInt(0) == 404)
            m_reasons->setText(tr("This download is no longer in the list."));
    });
}

void DownloadInsightDialog::setPortHint(int nets)
{
    QStringList names;
    if (nets & FirewalledEd2k)
        names << tr("eD2K: Low ID");
    if (nets & FirewalledKad)
        names << tr("Kad: firewalled");
    if (nets & FirewalledEd3k)
        names << tr("ed3k: firewalled");
    if (!names.isEmpty())
        m_portHintText->setText(tr("You need to configure your ports, other clients cannot connect to you (%1).")
                                    .arg(names.join(QStringLiteral(", "))));
    m_portHint->setVisible(!names.isEmpty());
}

} // namespace eMule
