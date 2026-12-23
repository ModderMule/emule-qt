/// @file Ed3kHidingGroup.cpp
/// @brief The "Hiding" group of the ed3k options — implementation.

#include "pch.h"
#include "dialogs/Ed3kHidingGroup.h"
#include "app/IpcClient.h"
#include "prefs/Preferences.h"
#include "utils/AsyncMessageBox.h"
#include "utils/Opcodes.h"
#include "IpcMessage.h"
#include "utils/ArgStr.h"

#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

Ed3kHidingGroup::Ed3kHidingGroup(IpcClient* ipc, QWidget* parent)
    : QGroupBox(tr("Hiding"), parent)
    , m_ipc(ipc)
{
    auto* layout = new QVBoxLayout(this);

    m_hideCheck = new QCheckBox(tr("Hide my node"), this);
    m_hideCheck->setToolTip(tr("New ed3k searches, downloads and shared files use the anonymous key and reach "
                               "other nodes only through paths of hops. Files keep the key they are under: "
                               "move one in Shared Files or Transfers."));
    layout->addWidget(m_hideCheck);

    // one widget per row: the General page fits small screens (760 px)
    auto* hopsRow = new QHBoxLayout;
    hopsRow->addWidget(new QLabel(tr("Hops:"), this));
    m_hopsSpin = new QSpinBox(this);
    m_hopsSpin->setRange(0, 3);
    m_hopsSpin->setToolTip(tr("Nodes between you and the others, for every connection and search. More hops "
                              "hide better and are slower. 0: deniable, not hidden - nobody stands in "
                              "between."));
    hopsRow->addWidget(m_hopsSpin);
    // hops.md §2.6: the client tells the user what 0 gives
    m_zeroHint = new QLabel(tr("0 = deniable, not hidden"), this);
    m_zeroHint->setEnabled(false);
    hopsRow->addWidget(m_zeroHint);
    hopsRow->addStretch();
    layout->addLayout(hopsRow);
    m_forwardCheck = new QCheckBox(tr("Forward for hiding nodes"), this);
    m_forwardCheck->setToolTip(tr("Your node carries encrypted traffic of other nodes that hide. Nodes at the end of "
                                  "a path see your address. It works only while your node is reachable enough "
                                  "(a router, or a suitable NAT). While \"Hide my node\" is on, forwarding is always on."));
    layout->addWidget(m_forwardCheck);
    auto* shareRow = new QHBoxLayout;
    shareRow->addWidget(new QLabel(tr("Share of the upload limit:"), this));
    m_shareSpin = new QSpinBox(this);
    m_shareSpin->setRange(1, 100);
    m_shareSpin->setSuffix(QStringLiteral(" %"));
    // hops.md §1, §5: always a hop for others while hiding
    m_shareSpin->setToolTip(tr("Forwarding carries traffic for other hiding nodes; while hiding, their traffic "
                               "covers your own. This share of the upload limit goes to their paths."));
    shareRow->addWidget(m_shareSpin);
    shareRow->addStretch();
    layout->addLayout(shareRow);

    // subscription.md §5.3: pass-sharing reports of the anonymous key only through a proxy of
    // their own; the ws= sources below use it too
    auto* reportRow = new QHBoxLayout;
    reportRow->addWidget(new QLabel(tr("Proxy for anonymous web requests:"), this));
    m_reportProxyType = new QComboBox(this);
    m_reportProxyType->addItem(tr("None (no reports)"), PROXYTYPE_NOPROXY);
    m_reportProxyType->addItem(QStringLiteral("HTTP"), PROXYTYPE_HTTP11);
    m_reportProxyType->addItem(QStringLiteral("SOCKS5"), PROXYTYPE_SOCKS5);
    m_reportProxyType->setToolTip(tr("Web requests under the anonymous key go only through this proxy, never directly "
                                     "nor through the normal proxy. Used for two things: telling the publisher of a set "
                                     "that an access pass is used on multiple devices, and the HTTP sources below. "
                                     "None: neither is done under the anonymous key."));
    reportRow->addWidget(m_reportProxyType);
    reportRow->addStretch();
    layout->addLayout(reportRow);
    auto* hostRow = new QHBoxLayout;
    hostRow->addWidget(new QLabel(tr("Host:"), this));
    m_reportProxyHost = new QLineEdit(this);
    hostRow->addWidget(m_reportProxyHost, 1);
    hostRow->addWidget(new QLabel(tr("Port:"), this));
    m_reportProxyPort = new QSpinBox(this);
    m_reportProxyPort->setRange(0, 65535);
    hostRow->addWidget(m_reportProxyPort);
    layout->addLayout(hostRow);
    auto* userRow = new QHBoxLayout;
    userRow->addWidget(new QLabel(tr("User:"), this));
    m_reportProxyUser = new QLineEdit(this);
    m_reportProxyUser->setPlaceholderText(tr("optional"));
    userRow->addWidget(m_reportProxyUser, 1);
    userRow->addWidget(new QLabel(tr("Password:"), this));
    m_reportProxyPass = new QLineEdit(this);
    m_reportProxyPass->setEchoMode(QLineEdit::Password);
    userRow->addWidget(m_reportProxyPass, 1);
    layout->addLayout(userRow);
    // hops.md §1: a link's ws= GET would show this address; through the proxy above only
    m_anonHttpCheck = new QCheckBox(tr("Use HTTP sources of anonymous downloads through this proxy"), this);
    m_anonHttpCheck->setToolTip(tr("ed3k links can name web sources (ws=). Under the anonymous key they are not "
                                   "used, as a direct download would show your address. On: they are fetched "
                                   "through this proxy only, never directly. The proxy's operator sees what you fetch."));
    layout->addWidget(m_anonHttpCheck);

    m_statusLabel = new QLabel(this);
    m_statusLabel->setWordWrap(true);
    layout->addWidget(m_statusLabel);
    m_newKeyBtn = new QPushButton(tr("New anonymous key..."), this);
    m_newKeyBtn->setToolTip(tr("A new anonymous identity. Queue places and what uploaders remember are lost."));
    connect(m_newKeyBtn, &QPushButton::clicked, this, &Ed3kHidingGroup::newAnonKey);
    layout->addWidget(m_newKeyBtn, 0, Qt::AlignLeft);

    auto* notes = new QLabel(notesText(), this);
    notes->setWordWrap(true);
    notes->setTextFormat(Qt::RichText);
    layout->addWidget(notes);

    connect(m_hideCheck, &QCheckBox::toggled, this, [this] {
        updateEnabled();
        if (!m_loading)
            emit changed();
    });
    connect(m_forwardCheck, &QCheckBox::toggled, this, [this] {
        updateEnabled();
        if (!m_loading)
            emit changed();
    });
    connect(m_anonHttpCheck, &QCheckBox::toggled, this, [this] {
        if (!m_loading)
            emit changed();
    });
    for (QSpinBox* spin : {m_hopsSpin, m_shareSpin, m_reportProxyPort})
        connect(spin, &QSpinBox::valueChanged, this, [this] {
            if (!m_loading)
                emit changed();
        });
    for (QLineEdit* edit : {m_reportProxyHost, m_reportProxyUser, m_reportProxyPass})
        connect(edit, &QLineEdit::textEdited, this, [this] {
            if (!m_loading)
                emit changed();
        });
    // the HTTP source switch needs a whole proxy (Preferences::ed3kReportProxy useProxy)
    connect(m_reportProxyHost, &QLineEdit::textChanged, this, &Ed3kHidingGroup::updateEnabled);
    connect(m_reportProxyPort, &QSpinBox::valueChanged, this, &Ed3kHidingGroup::updateEnabled);
    connect(m_reportProxyType, &QComboBox::currentIndexChanged, this, [this] {
        updateEnabled();
        if (!m_loading)
            emit changed();
    });
    applyStatus({});
    updateEnabled();
}

void Ed3kHidingGroup::load(const QCborMap& p)
{
    m_loading = true;
    m_hideCheck->setChecked(p.value(QStringLiteral("ed3kHide")).toBool(false));
    m_hopsSpin->setValue(int(p.value(QStringLiteral("ed3kHops")).toInteger(1)));
    m_forwardCheck->setChecked(p.value(QStringLiteral("ed3kForward")).toBool(true));
    m_shareSpin->setValue(int(p.value(QStringLiteral("ed3kHopShare")).toInteger(25)));
    const int type = Preferences::reportProxyType(int(p.value(QStringLiteral("ed3kReportProxyType")).toInteger(0)));
    m_reportProxyType->setCurrentIndex(std::max(0, m_reportProxyType->findData(type)));
    m_reportProxyHost->setText(p.value(QStringLiteral("ed3kReportProxyHost")).toString());
    m_reportProxyPort->setValue(int(p.value(QStringLiteral("ed3kReportProxyPort")).toInteger(0)));
    m_reportProxyUser->setText(p.value(QStringLiteral("ed3kReportProxyUser")).toString());
    m_reportProxyPass->setText(p.value(QStringLiteral("ed3kReportProxyPassword")).toString());
    m_anonHttpCheck->setChecked(p.value(QStringLiteral("ed3kAnonHttp")).toBool(false));
    updateEnabled();
    m_loading = false;
}

void Ed3kHidingGroup::appendTo(IpcMessage& req) const
{
    req.append(QStringLiteral("ed3kHide"));
    req.append(m_hideCheck->isChecked());
    req.append(QStringLiteral("ed3kHops"));
    req.append(qint64(m_hopsSpin->value()));
    req.append(QStringLiteral("ed3kHopShare"));
    req.append(qint64(m_shareSpin->value()));
    req.append(QStringLiteral("ed3kForward"));
    req.append(m_forwardCheck->isChecked());
    req.append(QStringLiteral("ed3kReportProxyType"));
    req.append(qint64(m_reportProxyType->currentData().toInt()));
    req.append(QStringLiteral("ed3kReportProxyHost"));
    req.append(m_reportProxyHost->text().trimmed());
    req.append(QStringLiteral("ed3kReportProxyPort"));
    req.append(qint64(m_reportProxyPort->value()));
    req.append(QStringLiteral("ed3kReportProxyUser"));
    req.append(m_reportProxyUser->text());
    req.append(QStringLiteral("ed3kReportProxyPassword"));
    req.append(m_reportProxyPass->text());
    req.append(QStringLiteral("ed3kAnonHttp"));
    req.append(m_anonHttpCheck->isChecked());
}

void Ed3kHidingGroup::saveLocal() const
{
    thePrefs.setEd3kHide(m_hideCheck->isChecked());
    thePrefs.setEd3kHops(m_hopsSpin->value());
    thePrefs.setEd3kHopShare(m_shareSpin->value());
    thePrefs.setEd3kForward(m_forwardCheck->isChecked());
    thePrefs.setEd3kReportProxyType(m_reportProxyType->currentData().toInt());
    thePrefs.setEd3kReportProxyHost(m_reportProxyHost->text());
    thePrefs.setEd3kReportProxyPort(m_reportProxyPort->value());
    thePrefs.setEd3kReportProxyUser(m_reportProxyUser->text());
    thePrefs.setEd3kReportProxyPassword(m_reportProxyPass->text());
    thePrefs.setEd3kAnonHttp(m_anonHttpCheck->isChecked());
}

void Ed3kHidingGroup::applyStatus(const QCborMap& h)
{
    if (h.isEmpty() || !h.value(QStringLiteral("running")).toBool()) {
        const qint64 files = h.value(QStringLiteral("anonFiles")).toInteger(0);
        const qint64 days = h.value(QStringLiteral("fallbackDays")).toInteger(0);
        if (files <= 0)
            m_statusLabel->setText(tr("Not hiding."));
        else if (days <= 0)   // ed3k.hideFallbackDays: 0
            m_statusLabel->setText(tr("Not hiding. %n file(s) under the anonymous key wait until hiding is on.", nullptr, int(files)));
        else   // + up to 7 random days (Ed3kHide::fallbackDue)
            m_statusLabel->setText(tr("Not hiding. %n file(s) under the anonymous key wait until hiding is on. Complete shared "
                                      "files move to your node key %1 to %2 days after hiding was turned off.",
                                      nullptr, int(files)).arg(days).arg(days + 7));
        return;
    }
    const qint64 built = h.value(QStringLiteral("built")).toInteger();
    const qint64 paths = h.value(QStringLiteral("paths")).toInteger();
    QString text = tr("Hiding as anonymous node %1: %2 of %3 path(s) built.")
                       .arg(argStr(h.value(QStringLiteral("nodeId")).toString()),
                            argStr(built),
                            argStr(paths));
    if (h.value(QStringLiteral("waitingForHops")).toBool())
        text += QLatin1Char(' ') + tr("Waiting for enough hops (20 known nodes that forward) before the first path.");
    // hops.md §2.6 Inwards: a leaf at 0 hops has no gate; the client tells its user so
    if (h.value(QStringLiteral("hops")).toInteger(1) == 0 && !h.value(QStringLiteral("shares")).toBool())
        text += QLatin1Char(' ') + tr("At 0 hops this computer (not a router) shares nothing under the anonymous key.");
    m_statusLabel->setText(text);
}

bool Ed3kHidingGroup::hideChecked() const
{
    return m_hideCheck->isChecked();
}

int Ed3kHidingGroup::hops() const
{
    return m_hopsSpin->value();
}

QString Ed3kHidingGroup::notesText()
{
    // hops.md §6: what it does and does not give
    return tr("<small>With 1 hop that one node sees everything: it is a relay, not anonymity. "
              "Each hop uploads every byte again: hiding is slower. "
              "Only nodes that hide make up the crowd: a small network hides little. "
              "eD2K, HTTP, hoster and LAN transfers never go through hops.</small>");
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kHidingGroup::newAnonKey()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    // hops.md §1: a new anonymous key loses the queue places and what uploaders remember
    if (QMessageBox::question(this, tr("Hiding"),
                              tr("A new anonymous key is a new anonymous identity: queue places and what uploaders "
                                 "remember of the old one are lost, and its running downloads start over at the "
                                 "sources.\n\nMake a new anonymous key?"),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::NewEd3kAnonKey), [self = QPointer<Ed3kHidingGroup>(this)](const IpcMessage& r) {
        if (!self)
            return;
        if (r.type() == IpcMsgType::Result && r.fieldBool(0)) {
            emit self->keyChanged();
            return;
        }
        const QString why = r.type() == IpcMsgType::Result ? r.fieldMap(1).value(QStringLiteral("error")).toString()
                                                           : r.fieldString(1);
        AsyncMessageBox::warning(self, tr("Hiding"), tr("No new anonymous key: %1").arg(why));
    });
}

void Ed3kHidingGroup::updateEnabled()
{
    const bool on = m_hideCheck->isChecked();
    m_hopsSpin->setEnabled(on);
    m_shareSpin->setEnabled(on || m_forwardCheck->isChecked());
    const bool proxy = m_reportProxyType->currentData().toInt() != PROXYTYPE_NOPROXY;
    for (QWidget* w : std::initializer_list<QWidget*>{m_reportProxyHost, m_reportProxyPort, m_reportProxyUser, m_reportProxyPass})
        w->setEnabled(proxy);
    // greyed out without a proxy (the core ignores the switch then)
    m_anonHttpCheck->setEnabled(proxy && !m_reportProxyHost->text().trimmed().isEmpty() && m_reportProxyPort->value() != 0);
}

} // namespace eMule
