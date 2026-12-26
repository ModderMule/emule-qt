#include "pch.h"
/// @file PhonePairDialog.cpp
/// @brief QR code + link a phone scans to reach this core.

#include "dialogs/PhonePairDialog.h"

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "utils/AsyncMessageBox.h"
#include "utils/DialogSizing.h"

#include <QCborArray>
#include <QCborMap>
#include <QGroupBox>
#include <QLabel>
#include <QListWidget>
#include <QPointer>
#include <QSignalBlocker>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace eMule {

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

PhonePairDialog::PhonePairDialog(const QString& token, const Tunnel& tunnel, const QList<Room>& rooms, QWidget* parent)
    : QrLinkDialog(tr("Pair Phone"),
                   tr("Scan this code with the qDonkey app, or send the link to the phone. The phone finds "
                      "this core through the ed3k network, at home and elsewhere, without a fixed address, a "
                      "forwarded port or a VPN. The code pairs one phone and is valid for 10 minutes."),
                   tr("Whoever scans the code has full control of the core."), parent)
    , m_token(token)
    , m_tunnel(tunnel)
    , m_rooms(rooms)
{
    if (!m_rooms.isEmpty())
        addRooms();
    if (!tunnel.published)
        addNote(tr("The core cannot be found through the ed3k network yet. Until it can, only a phone "
                   "on the same network can pair."));
    setLink(pairLink(m_token, m_tunnel, checkedCodes()));
    DialogSizing::applySize(this, QSize(420, 540), QSize(540, m_rooms.isEmpty() ? 660 : 840));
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
    ipc->sendRequest(std::move(req), [parent = QPointer(parent), ipc = QPointer(ipc), token](const Ipc::IpcMessage& resp) {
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
        const auto show = [parent, token, tunnel](const QList<Room>& rooms) {
            // not inside the reply: the dialog runs its own event loop
            QTimer::singleShot(0, parent, [parent, token, tunnel, rooms] {
                PhonePairDialog dlg(token, tunnel, rooms, parent);
                dlg.exec();
            });
        };
        if (!ipc) {
            show({});
            return;
        }
        // the ed3k rooms, then our member keys in them; without them (a remote core) the pairing alone
        ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetEd3kRooms), [parent, ipc, show](const Ipc::IpcMessage& r) {
            if (!parent)
                return;
            const QCborArray rows = r.isValid() && r.fieldBool(0) ? r.fieldMap(1).value(QStringLiteral("rooms")).toArray() : QCborArray();
            QStringList ids;
            for (const QCborValue& v : rows)
                ids.append(v.toMap().value(QStringLiteral("room")).toString());
            if (ids.isEmpty() || !ipc) {
                show({});
                return;
            }
            ipc->exportEd3kRoomIdentities(ids, [parent, rows, show](const Ipc::IpcMessage& e) {
                if (parent)
                    show(e.isValid() && e.fieldBool(0) ? roomsOf(rows, e.fieldMap(1).value(QStringLiteral("identities")).toMap())
                                                       : QList<Room>());
            });
        });
    });
}

QList<PhonePairDialog::Room> PhonePairDialog::roomsOf(const QCborArray& rows, const QCborMap& identities)
{
    QList<Room> out;
    for (const QCborValue& v : rows) {
        const QCborMap m = v.toMap();
        Room r;
        const QString id = m.value(QStringLiteral("room")).toString();
        r.code = identities.value(id).toString();
        if (r.code.isEmpty())
            continue;
        r.title = m.value(QStringLiteral("title")).toString();
        if (r.title.isEmpty())
            r.title = id.left(8);
        r.isPrivate = m.value(QStringLiteral("private")).toBool();
        // the phone posts under its own node: that would tie the hidden member to it
        r.anonymous = m.value(QStringLiteral("key")).toString() == u"Anonymous";
        out.append(r);
    }
    // those checked at first lead
    std::ranges::stable_sort(out, std::ranges::greater{}, &Room::checkedAtFirst);
    return out;
}

QString PhonePairDialog::pairLink(const QString& token, const Tunnel& tunnel, const QStringList& identities)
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
    add(QLatin1StringView("i"), identities.join(u','));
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

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void PhonePairDialog::addRooms()
{
    auto* group = new QGroupBox(tr("Your identity in these ed3k rooms"), this);
    auto* box = new QVBoxLayout(group);
    box->addWidget(new QLabel(tr("The phone can then post as you there without this core:"), group));
    m_list = new QListWidget(group);
    m_list->setObjectName(QStringLiteral("pairRooms"));
    m_list->setMinimumHeight(90);
    box->addWidget(m_list, 1);
    m_full = new QLabel(group);
    m_full->setObjectName(QStringLiteral("pairRoomsFull"));
    m_full->setWordWrap(true);
    m_full->hide();
    box->addWidget(m_full);

    QStringList codes;
    for (const Room& r : std::as_const(m_rooms)) {
        QString text = r.title;
        if (r.anonymous)
            text = tr("%1 (anonymous key)").arg(r.title);
        else if (r.isPrivate)
            text = tr("%1 (private)").arg(r.title);
        auto* item = new QListWidgetItem(text, m_list);
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        if (r.anonymous)
            item->setToolTip(tr("You are in this room under the anonymous key. A phone that has it shows its own "
                                "address to the room gateway."));
        else if (r.isPrivate)
            item->setToolTip(tr("The code then also holds the room's secret link."));
        // as many as the code has room for
        const bool on = r.checkedAtFirst() && pairLink(m_token, m_tunnel, codes + QStringList{r.code}).size() <= kMaxLink;
        if (on)
            codes.append(r.code);
        item->setCheckState(on ? Qt::Checked : Qt::Unchecked);
    }
    addExtra(group);
    connect(m_list, &QListWidget::itemChanged, this, &PhonePairDialog::onRoomChanged);
}

void PhonePairDialog::onRoomChanged(QListWidgetItem* item)
{
    QString link = pairLink(m_token, m_tunnel, checkedCodes());
    const bool full = item->checkState() == Qt::Checked && link.size() > kMaxLink;
    if (full) {
        const QSignalBlocker quiet(m_list);
        item->setCheckState(Qt::Unchecked);
        link = pairLink(m_token, m_tunnel, checkedCodes());
        m_full->setText(tr("The code is full. Uncheck another room first, or export this one from its menu under IRC › Rooms (ed3k)."));
    }
    m_full->setVisible(full);
    setLink(link);
}

QStringList PhonePairDialog::checkedCodes() const
{
    QStringList out;
    for (int i = 0; m_list && i < m_list->count(); ++i)
        if (m_list->item(i)->checkState() == Qt::Checked)
            out.append(m_rooms.at(i).code);
    return out;
}

} // namespace eMule
