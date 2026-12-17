#include "pch.h"
/// @file BtSecurityPage.cpp
/// @brief Options > BitTorrent > Security — implementation.

#include "dialogs/BtSecurityPage.h"

#include "app/IpcClient.h"
#include "prefs/Preferences.h"
#include "utils/UrlPrefField.h"
#include "IpcMessage.h"

#include <QCborArray>
#include <QCheckBox>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QUrl>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

BtSecurityPage::BtSecurityPage(IpcClient* ipc, QWidget* parent)
    : QWidget(parent)
    , m_ipc(ipc)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);

    auto* note = new QLabel(tr("Peers found here get no uploads from you. Bans show in the Torrent Verbose log."), this);
    note->setWordWrap(true);
    layout->addWidget(note);
    m_skipPrivateCheck = new QCheckBox(tr("Disable for anti-leech trackers (ALT)"), this);
    m_skipPrivateCheck->setToolTip(tr("Torrents of private trackers are left out of everything on this page. These trackers "
                                      "deal with leechers themselves, and your uploads there count for your ratio."));
    m_skipPrivateCheck->setChecked(true);
    layout->addWidget(m_skipPrivateCheck);

    // --- Anti-Leecher ---
    auto* leechGroup = new QGroupBox(tr("Anti-Leecher"), this);
    auto* leechLayout = new QVBoxLayout(leechGroup);
    m_antiLeechCheck = new QCheckBox(tr("Detect leechers by their behaviour"), leechGroup);
    m_antiLeechCheck->setToolTip(tr("Compares what a peer took from you with the progress it reports. Peers that hide "
                                    "or reset their progress, or take a torrent more than 1.5 times, get no uploads "
                                    "for 24 hours. Torrents under 50 MB are not checked."));
    leechLayout->addWidget(m_antiLeechCheck);
    m_clientsCheck = new QCheckBox(tr("Ban known leecher clients"), leechGroup);
    m_clientsCheck->setToolTip(tr("By peer ID and client name: offline downloaders and traffic burners."));
    leechLayout->addWidget(m_clientsCheck);
    layout->addWidget(leechGroup);

    // --- IP Filter ---
    auto* listGroup = new QGroupBox(tr("IP Filter (torrents only)"), this);
    auto* listLayout = new QVBoxLayout(listGroup);
    auto* listRow = new QHBoxLayout;
    m_listCheck = new QCheckBox(tr("Use the BTN IP filter"), listGroup);
    m_listCheck->setToolTip(tr("A public list of leecher addresses by the PeerBanHelper community (BTN-Collected-Rules, "
                               "CC BY 4.0). Most of it bans whole cities in China, so it also hits honest peers "
                               "there. The IP filter of the Security page is not changed."));
    listRow->addWidget(m_listCheck);
    listRow->addSpacing(10);
    m_reloadBtn = new QPushButton(tr("Reload"), listGroup);
    connect(m_reloadBtn, &QPushButton::clicked, this, &BtSecurityPage::reloadList);
    listRow->addWidget(m_reloadBtn);
    m_editBtn = new QPushButton(tr("Edit..."), listGroup);
    connect(m_editBtn, &QPushButton::clicked, this, &BtSecurityPage::editList);
    listRow->addWidget(m_editBtn);
    listRow->addStretch();
    listLayout->addLayout(listRow);

    auto* urlLabel = new QLabel(tr("Update from URL: (filter.dat-, PeerGuardian- or CIDR-format, .gz/.zip accepted)"),
                                listGroup);
    urlLabel->setWordWrap(true);
    listLayout->addWidget(urlLabel);
    auto* urlRow = new QHBoxLayout;
    m_urlEdit = new QLineEdit(listGroup);
    showUrlPref(m_urlEdit, QString(Preferences::kDefaultBtIpFilterUrl));
    m_urlEdit->setPlaceholderText(QString(Preferences::kDefaultBtIpFilterUrl));
    urlRow->addWidget(m_urlEdit);
    m_loadBtn = new QPushButton(tr("Load"), listGroup);
    connect(m_loadBtn, &QPushButton::clicked, this, &BtSecurityPage::downloadList);
    urlRow->addWidget(m_loadBtn);
    listLayout->addLayout(urlRow);

    auto* autoRow = new QHBoxLayout;
    m_autoCheck = new QCheckBox(tr("Update automatically every"), listGroup);
    autoRow->addWidget(m_autoCheck);
    m_daysSpin = new QSpinBox(listGroup);
    m_daysSpin->setRange(1, Preferences::kMaxBtIpFilterUpdateDays);
    m_daysSpin->setValue(Preferences::kDefaultBtIpFilterUpdateDays);
    m_daysSpin->setSuffix(tr(" days"));
    autoRow->addWidget(m_daysSpin);
    autoRow->addStretch();
    listLayout->addLayout(autoRow);
    layout->addWidget(listGroup);
    layout->addStretch();

    for (QCheckBox* box : {m_skipPrivateCheck, m_antiLeechCheck, m_clientsCheck, m_listCheck, m_autoCheck})
        connect(box, &QCheckBox::toggled, this, &BtSecurityPage::changed);
    for (QCheckBox* box : {m_listCheck, m_autoCheck})
        connect(box, &QCheckBox::toggled, this, &BtSecurityPage::updateEnabled);
    connect(m_urlEdit, &QLineEdit::textEdited, this, &BtSecurityPage::changed);
    connect(m_daysSpin, &QSpinBox::valueChanged, this, &BtSecurityPage::changed);
    updateEnabled();
}

void BtSecurityPage::load(const QCborMap& prefs)
{
    const QSignalBlocker b1(m_antiLeechCheck), b2(m_clientsCheck), b3(m_listCheck), b4(m_urlEdit), b5(m_autoCheck),
        b6(m_daysSpin), b7(m_skipPrivateCheck);
    m_skipPrivateCheck->setChecked(prefs.value(QStringLiteral("btAntiLeechSkipPrivate")).toBool(true));
    m_antiLeechCheck->setChecked(prefs.value(QStringLiteral("btAntiLeech")).toBool(false));
    m_clientsCheck->setChecked(prefs.value(QStringLiteral("btBanLeecherClients")).toBool(false));
    m_listCheck->setChecked(prefs.value(QStringLiteral("btIpFilter")).toBool(false));
    const QString saved = prefs.value(QStringLiteral("btIpFilterUrl")).toString().trimmed();
    showUrlPref(m_urlEdit, saved.isEmpty() ? QString(Preferences::kDefaultBtIpFilterUrl) : saved);
    m_autoCheck->setChecked(prefs.value(QStringLiteral("btIpFilterAutoUpdate")).toBool(false));
    m_daysSpin->setValue(int(prefs.value(QStringLiteral("btIpFilterUpdateDays"))
                                  .toInteger(Preferences::kDefaultBtIpFilterUpdateDays)));
    updateEnabled();
}

void BtSecurityPage::appendTo(IpcMessage& req) const
{
    const auto put = [&req](const char* key, const QCborValue& v) {
        req.append(QString::fromLatin1(key));
        req.append(v);
    };
    put("btAntiLeechSkipPrivate", m_skipPrivateCheck->isChecked());
    put("btAntiLeech", m_antiLeechCheck->isChecked());
    put("btBanLeecherClients", m_clientsCheck->isChecked());
    // the URL first: switching the list on may fetch it
    put("btIpFilterUrl", url());
    put("btIpFilterUpdateDays", qint64(m_daysSpin->value()));
    put("btIpFilterAutoUpdate", m_autoCheck->isChecked());
    put("btIpFilter", m_listCheck->isChecked());
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void BtSecurityPage::updateEnabled()
{
    const bool on = m_listCheck->isChecked();
    for (QWidget* w : std::initializer_list<QWidget*>{m_urlEdit, m_loadBtn, m_reloadBtn, m_autoCheck})
        w->setEnabled(on);
    m_loadBtn->setEnabled(on && !m_loading);
    m_daysSpin->setEnabled(on && m_autoCheck->isChecked());
    // the file is the core's: not here with a remote one
    const bool local = !m_ipc || m_ipc->isLocalConnection();
    m_editBtn->setEnabled(on && local);
    m_editBtn->setToolTip(local ? QString() : tr("The list is on the core's computer: BT/ipfilter.dat in its config folder"));
}

void BtSecurityPage::downloadList()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_loading = true;
    m_loadBtn->setEnabled(false);
    m_loadBtn->setText(tr("Loading..."));
    IpcMessage req(IpcMsgType::UpdateIpFilterNow);
    req.append(url());
    req.append(true);
    m_ipc->sendRequest(std::move(req), [this, self = QPointer<BtSecurityPage>(this)](const IpcMessage& resp) {
        if (!self)
            return;
        m_loading = false;
        m_loadBtn->setText(tr("Load"));
        updateEnabled();
        const bool answered = resp.isValid() && resp.type() == IpcMsgType::Result && resp.fieldBool(0);
        const QCborArray out = answered ? resp.field(1).toArray() : QCborArray();
        // the box runs its own event loop: not inside the reply's dispatch
        QTimer::singleShot(0, this, [this, answered, out] {
            if (!out.at(0).toBool()) {
                QMessageBox::warning(this, tr("IP Filter"),
                                     tr("Failed to download IP filter: %1")
                                         .arg(answered ? out.at(2).toString() : tr("the core did not answer")));
                return;
            }
            QMessageBox::information(this, tr("IP Filter"),
                                     tr("IP filter updated and reloaded (%n range(s)).", nullptr, int(out.at(1).toInteger())));
        });
    });
}

void BtSecurityPage::reloadList()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::ReloadIPFilter);
    req.append(true);
    m_ipc->sendRequest(std::move(req));
}

void BtSecurityPage::editList()
{
    const QDir dir(thePrefs.btStateDir());
    const QString path = dir.filePath(QStringLiteral("ipfilter.dat"));
    if (!QFile::exists(path)) {
        // an empty file, so the editor can open it
        QFile f(path);
        if (!dir.mkpath(QStringLiteral(".")) || !f.open(QIODevice::WriteOnly))
            return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

QString BtSecurityPage::url() const
{
    return urlPrefFieldValue(m_urlEdit, Preferences::kDefaultBtIpFilterUrl);
}

} // namespace eMule
