#include "pch.h"
/// @file PhonePairDialog.cpp
/// @brief QR code + link a phone scans to reach this core.

#include "dialogs/PhonePairDialog.h"

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "utils/AsyncMessageBox.h"
#include "utils/DialogSizing.h"
#include "utils/qrcodegen/qrcodegen.hpp"

#include <QApplication>
#include <QCborArray>
#include <QCborMap>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

namespace {

/// Black-on-white QR of @p text, 4-module quiet zone, @p scale px per module
QImage qrImage(const QString& text, int scale)
{
    using qrcodegen::QrCode;
    const QrCode qr = QrCode::encodeText(text.toUtf8().constData(), QrCode::Ecc::MEDIUM);
    constexpr int border = 4;
    const int n = qr.getSize() + 2 * border;
    QImage img(n, n, QImage::Format_Mono);
    img.fill(1);
    for (int y = 0; y < qr.getSize(); ++y)
        for (int x = 0; x < qr.getSize(); ++x)
            if (qr.getModule(x, y))
                img.setPixel(x + border, y + border, 0);
    return img.scaled(n * scale, n * scale, Qt::IgnoreAspectRatio, Qt::FastTransformation);
}

} // namespace

PhonePairTunnel PhonePairTunnel::fromIdentity(const QCborMap& m)
{
    PhonePairTunnel t;
    if (!m.value(QStringLiteral("tunnel")).toBool())
        return t;
    const auto list = [&m](const QString& key) {
        QStringList out;
        for (const QCborValue& v : m.value(key).toArray())
            out.append(v.toString());
        return out;
    };
    t.nodeId = m.value(QStringLiteral("nodeId")).toString();
    t.pairSecret = m.value(QStringLiteral("pairSecret")).toString();
    t.friendLink = m.value(QStringLiteral("pairLink")).toString();
    t.seeds = list(QStringLiteral("seeds"));
    t.lan = list(QStringLiteral("lan"));
    t.published = !t.seeds.isEmpty()
        && (!m.value(QStringLiteral("endpoints")).toArray().isEmpty() || !m.value(QStringLiteral("relays")).toArray().isEmpty());
    return t;
}

bool PhonePairTunnel::isValid() const
{
    return !nodeId.isEmpty() && !pairSecret.isEmpty() && !friendLink.isEmpty();
}

PhonePairDialog::PhonePairDialog(const QString& token, const Tunnel& tunnel, QWidget* parent)
    : RememberedSizeDialog(parent)
{
    setWindowTitle(tr("Pair Phone"));
    auto* layout = new QVBoxLayout(this);

    const auto addText = [this, layout](const QString& text, bool note) {
        auto* label = new QLabel(text, this);
        label->setWordWrap(true);
        if (note)
            label->setStyleSheet(QStringLiteral("color: gray; font-style: italic;"));
        DialogSizing::enableHeightForWidth(label);
        layout->addWidget(label);
    };
    addText(tr("Scan this code with the qDonkey app, or send the link to the phone. The phone finds "
               "this core through the ed3k network, at home and elsewhere, without a fixed address, a "
               "forwarded port or a VPN. The code pairs one phone and is valid for 10 minutes."), false);

    const QString link = pairLink(token, tunnel);
    auto* qrLabel = new QLabel(this);
    qrLabel->setAlignment(Qt::AlignCenter);
    // a longer link has more modules: keep the code about the same size
    qrLabel->setPixmap(QPixmap::fromImage(qrImage(link, link.size() > 200 ? 4 : 6)));
    layout->addWidget(qrLabel, 1);

    auto* linkRow = new QHBoxLayout;
    auto* linkEdit = new QLineEdit(link, this);
    linkEdit->setReadOnly(true);
    linkEdit->setCursorPosition(0);
    auto* copyBtn = new QPushButton(tr("Copy Link"), this);
    linkRow->addWidget(linkEdit, 1);
    linkRow->addWidget(copyBtn);
    layout->addLayout(linkRow);

    addText(tr("Whoever scans the code has full control of the core."), true);
    if (!tunnel.published)
        addText(tr("The core cannot be found through the ed3k network yet. Until it can, only a phone "
                   "on the same network can pair."), true);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    layout->addWidget(buttons);

    connect(copyBtn, &QPushButton::clicked, this, [link] { QApplication::clipboard()->setText(link); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    DialogSizing::applySize(this, QSize(420, 540), QSize(460, 600));
}

void PhonePairDialog::request(IpcClient* ipc, const QString& token, QWidget* parent)
{
    if (!ipc || !ipc->isConnected() || token.isEmpty()) {
        AsyncMessageBox::warning(parent, tr("Pair Phone"),
                                 token.isEmpty() ? tr("The core's token is not known here.")
                                                 : tr("Not connected to the core."));
        return;
    }
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetIpcIdentity);
    req.append(true);
    ipc->sendRequest(std::move(req), [parent = QPointer(parent), token](const Ipc::IpcMessage& resp) {
        if (!parent)
            return;
        if (!resp.isValid() || !resp.fieldBool(0)) {
            AsyncMessageBox::warning(parent, tr("Pair Phone"), tr("The core did not answer."));
            return;
        }
        const Tunnel tunnel = Tunnel::fromIdentity(resp.fieldMap(1));
        if (!tunnel.isValid()) {
            AsyncMessageBox::warning(parent, tr("Pair Phone"),
                                     tr("The phone finds this core through the ed3k network, and ed3k is not "
                                        "running on the core or its friends extension is off.\n\n"
                                        "Turn it on in the ed3k options, connect, and try again."));
            return;
        }
        // not inside the reply: the dialog runs its own event loop
        QTimer::singleShot(0, parent, [parent, token, tunnel] {
            PhonePairDialog dlg(token, tunnel, parent);
            dlg.exec();
        });
    });
}

QString PhonePairDialog::pairLink(const QString& token, const Tunnel& tunnel)
{
    QStringList items;
    // each value percent-encoded by hand: a token may hold & = + %
    const auto add = [&items](QLatin1StringView key, const QString& value) {
        if (!value.isEmpty())
            items.append(key + u'=' + QString::fromLatin1(QUrl::toPercentEncoding(value, ":@,")));
    };
    add(QLatin1StringView("n"), tunnel.nodeId.toLower());
    add(QLatin1StringView("ps"), tunnel.pairSecret.toLower());
    add(QLatin1StringView("f"), tunnel.friendLink);
    add(QLatin1StringView("s"), pickSeeds(tunnel.seeds, 4).join(u','));
    add(QLatin1StringView("l"), tunnel.lan.join(u','));
    add(QLatin1StringView("t"), token);
    return QStringLiteral("qdonkey://pair?") + items.join(u'&');
}

QStringList PhonePairDialog::pickSeeds(const QStringList& seeds, int max)
{
    // "<node>@[v6]:port": one of them is enough next to IPv4, which every phone network has
    QStringList v4, v6;
    for (const QString& s : seeds)
        (s.contains(u'[') ? v6 : v4).append(s);
    const qsizetype keep6 = v4.isEmpty() ? max : std::max<qsizetype>(max - v4.size(), 1);
    const QStringList six = v6.first(std::min(v6.size(), keep6));
    return v4.first(std::min<qsizetype>(v4.size(), max - six.size())) + six;
}

} // namespace eMule
