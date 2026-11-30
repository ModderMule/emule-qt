#include "dialogs/HosterProxyDialog.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "app/IpcClient.h"
#include "utils/ArgStr.h"
#include "utils/CreditsText.h"

#include <QCborArray>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPointer>
#include <QStringList>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Column { ColProxy, ColState, ColPieces, ColFloor, ColPrice, ColPaid, ColCompared, ColCount };

QString stateText(const QString& state, qint64 resumeAt)
{
    if (state == u"turn")
        return HosterProxyDialog::tr("Sending");
    if (state == u"queued")
        return HosterProxyDialog::tr("Queued");
    if (state == u"checking")
        return HosterProxyDialog::tr("Checking the link");
    if (state == u"connected")
        return HosterProxyDialog::tr("Connected");
    if (state == u"waiting")
        return HosterProxyDialog::tr("Waiting until %1")
            .arg(QLocale().toString(QDateTime::fromSecsSinceEpoch(resumeAt), QLocale::ShortFormat));
    if (state == u"dropped")
        return HosterProxyDialog::tr("Dropped");
    return HosterProxyDialog::tr("Not connected");
}

QString mirrorText(const QString& state, const QString& by)
{
    if (state == u"out")
        return HosterProxyDialog::tr("another file, not used");
    if (state == u"left")
        return HosterProxyDialog::tr("replaced at its hoster, no longer used");
    if (state == u"no")
        return HosterProxyDialog::tr("not shown to be the same file");
    if (state == u"waiting")
        return HosterProxyDialog::tr("one piece is compared first");
    if (by == u"root")
        return HosterProxyDialog::tr("same file (ed3k root)");
    return by == u"kad" ? HosterProxyDialog::tr("same file by Kad records") : HosterProxyDialog::tr("same checksum");
}

} // namespace

HosterProxyDialog::HosterProxyDialog(IpcClient* ipc, qint64 item, const QString& name, QWidget* parent)
    : RememberedSizeDialog(parent), m_ipc(ipc), m_item(item)
{
    setWindowTitle(tr("Proxies of %1").arg(name));
    setAttribute(Qt::WA_DeleteOnClose);
    auto* layout = new QVBoxLayout(this);
    m_summary = new QLabel(this);
    m_summary->setWordWrap(true);
    layout->addWidget(m_summary);
    m_tree = new QTreeWidget(this);
    m_tree->setRootIsDecorated(false);
    m_tree->setAlternatingRowColors(true);
    m_tree->setHeaderLabels({tr("Proxy"), tr("Status"), tr("Pieces"), tr("Lowest price"), tr("Price"), tr("Paid"), tr("Compared")});
    m_tree->headerItem()->setToolTip(ColCompared, tr("A piece of it was the same when fetched with your own account, or at a proxy of another network"));
    m_tree->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    layout->addWidget(m_tree, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    resize(680, 280);
    m_timer.setInterval(2000);
    connect(&m_timer, &QTimer::timeout, this, &HosterProxyDialog::refresh);
    m_timer.start();
    refresh();
}

void HosterProxyDialog::apply(const QCborMap& info)
{
    QString text = tr("Paid for this file: %1. Paid to proxies today: %2.")
                       .arg(creditsText(info.value(QStringLiteral("spent")).toInteger()),
                            creditsText(info.value(QStringLiteral("spentToday")).toInteger()));
    if (const qint64 n = info.value(QStringLiteral("disputes")).toInteger(); n > 0)
        text += QLatin1Char(' ') + tr("%n piece(s) differ between proxies, a third one decides.", nullptr, int(n));
    if (const qint64 n = info.value(QStringLiteral("ownChecked")).toInteger(); n > 0)
        text += QLatin1Char(' ') + tr("%n piece(s) checked with your own account.", nullptr, int(n));
    if (const qint64 n = info.value(QStringLiteral("ownInconclusive")).toInteger(); n > 0)
        text += QLatin1Char(' ') + tr("%n of them differ, but too late to blame the proxy: the hoster may have replaced the file.", nullptr, int(n));
    if (!info.value(QStringLiteral("checksum")).toString().isEmpty())
        text += QLatin1Char(' ') + tr("Two proxies tell the same checksum (a claim, no proof).");
    QStringList used;
    QStringList notes;
    for (const QCborValue& v : info.value(QStringLiteral("mirrors")).toArray()) {
        const QCborMap m = v.toMap();
        const QString host = m.value(QStringLiteral("host")).toString();
        const QString state = m.value(QStringLiteral("state")).toString();
        if (m.value(QStringLiteral("pieces")).toInteger() > 0 || state == u"used")
            used << host;
        notes << QStringLiteral("%1: %2").arg(host, mirrorText(state, m.value(QStringLiteral("by")).toString()));
    }
    if (!used.isEmpty())
        text += QLatin1Char(' ') + tr("Other links used: %1.").arg(used.join(QStringLiteral(", ")));
    if (info.value(QStringLiteral("kadOnly")).toBool())
        text += QLatin1Char(' ') + tr("Only Kad records say that its links are the same file.");
    m_summary->setText(text);
    m_summary->setToolTip(notes.join(QLatin1Char('\n')));
    const QCborArray rows = info.value(QStringLiteral("proxies")).toArray();
    while (m_tree->topLevelItemCount() > rows.size())
        delete m_tree->takeTopLevelItem(m_tree->topLevelItemCount() - 1);
    for (qsizetype i = 0; i < rows.size(); ++i) {
        const QCborMap p = rows.at(i).toMap();
        QTreeWidgetItem* row = m_tree->topLevelItem(int(i));
        if (!row)
            row = new QTreeWidgetItem(m_tree);
        const QString node = p.value(QStringLiteral("node")).toString();
        row->setText(ColProxy, node.left(8));
        const QString host = p.value(QStringLiteral("host")).toString();
        row->setToolTip(ColProxy, host.isEmpty() ? node : node + QLatin1Char('\n') + host);
        const QString note = p.value(QStringLiteral("note")).toString();
        row->setText(ColState, stateText(p.value(QStringLiteral("state")).toString(), p.value(QStringLiteral("resumeAt")).toInteger()));
        row->setToolTip(ColState, note);
        row->setText(ColPieces, QString::number(p.value(QStringLiteral("pieces")).toInteger()));
        row->setText(ColFloor, creditsText(p.value(QStringLiteral("floor")).toInteger()));
        const qint64 price = p.value(QStringLiteral("price")).toInteger();
        row->setText(ColPrice, price > 0 ? creditsText(price) : QString());
        row->setText(ColPaid, creditsText(p.value(QStringLiteral("paid")).toInteger()));
        row->setText(ColCompared, p.value(QStringLiteral("ownSampled")).toBool() ? tr("Own account")
                                     : p.value(QStringLiteral("sampled")).toBool()  ? tr("Yes")
                                                                                    : tr("No"));
    }
}

QString HosterProxyDialog::creditsText(qint64 micro)
{
    return tr("%1 credits").arg(creditsNumber(micro));
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void HosterProxyDialog::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GetHosterProxyBuy);
    req.append(m_item);
    m_ipc->sendRequest(std::move(req), [self = QPointer<HosterProxyDialog>(this)](const IpcMessage& msg) {
        if (!self)
            return;
        if (msg.fieldBool(0))
            self->apply(msg.fieldMap(1));
        else
            self->m_summary->setText(tr("Nothing downloaded through proxies."));
    });
}

} // namespace eMule
