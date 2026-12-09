#include "pch.h"
/// @file Ed3kHosterUploadPage.cpp
/// @brief Options > ed3k > Hoster Upload — implementation.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "dialogs/Ed3kHosterUploadPage.h"

#include "IpcMessage.h"
#include "prefs/Preferences.h"

#include <QCborArray>
#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QVBoxLayout>

#include <vector>

namespace eMule {

namespace {

/// Left-aligned rows (macOS centers forms), only line edits take the full width; mirrored in RTL.
QFormLayout* newForm()
{
    auto* form = new QFormLayout;
    form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    return form;
}

QSpinBox* newSpin(QWidget* parent, int lo, int hi, const QString& suffix = {})
{
    auto* spin = new QSpinBox(parent);
    spin->setRange(lo, hi);
    if (!suffix.isEmpty())
        spin->setSuffix(suffix);
    return spin;
}

QStringList listOf(const QCborValue& v)
{
    QStringList out;
    for (const QCborValue& x : v.toArray())
        out.append(x.toString());
    return out;
}

QStringList splitList(const QString& text)
{
    QStringList out;
    for (const QString& s : text.split(QLatin1Char(';'), Qt::SkipEmptyParts))
        if (const QString t = s.trimmed(); !t.isEmpty())
            out.append(t);
    return out;
}

} // namespace

Ed3kHosterUploadPage::Ed3kHosterUploadPage(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);

    m_enabledCheck = new QCheckBox(tr("Upload shared files to file hosters"), this);
    m_enabledCheck->setToolTip(tr("Files go up with the accounts of Options › ed3k › Hoster, split into volumes of one "
                                  "size, and their links are published over ed3k so others can download them from the "
                                  "hosters too."));
    layout->addWidget(m_enabledCheck);

    m_settings = new QWidget(this);
    auto* settingsLayout = new QVBoxLayout(m_settings);
    settingsLayout->setContentsMargins(0, 0, 0, 0);

    // --- hosters ---
    auto* hostGroup = new QGroupBox(tr("Hosters"), m_settings);
    auto* hostLayout = new QVBoxLayout(hostGroup);
    auto* hostHint = new QLabel(tr("Hosters with an account in Options › ed3k › Hoster. Checked ones take uploads, "
                                   "in this order."), hostGroup);
    hostHint->setWordWrap(true);
    hostLayout->addWidget(hostHint);
    auto* hostRow = new QHBoxLayout;
    m_hostsList = new QListWidget(hostGroup);
    m_hostsList->setMinimumHeight(90);
    hostRow->addWidget(m_hostsList, 1);
    auto* moveCol = new QVBoxLayout;
    auto* upButton = new QPushButton(tr("Up"), hostGroup);
    auto* downButton = new QPushButton(tr("Down"), hostGroup);
    moveCol->addWidget(upButton);
    moveCol->addWidget(downButton);
    moveCol->addStretch();
    hostRow->addLayout(moveCol);
    hostLayout->addLayout(hostRow);
    auto* hostForm = newForm();
    m_copiesSpin = newSpin(hostGroup, 1, 8);
    m_copiesSpin->setToolTip(tr("Each volume goes to this many hosters."));
    hostForm->addRow(tr("Copies per volume:"), m_copiesSpin);
    hostLayout->addLayout(hostForm);
    settingsLayout->addWidget(hostGroup);

    // --- archive ---
    auto* packGroup = new QGroupBox(tr("Archive"), m_settings);
    auto* packForm = newForm();
    packGroup->setLayout(packForm);
    m_partSpin = newSpin(packGroup, Ed3kHosterUploadPrefs::kPartSizeMin, Ed3kHosterUploadPrefs::kPartSizeMax, tr(" MB"));
    m_partSpin->setToolTip(tr("Every hoster gets volumes of the same size, so a volume from one hoster can stand in for "
                              "the same volume from another."));
    packForm->addRow(tr("Volume size:"), m_partSpin);
    m_modeCombo = new QComboBox(packGroup);
    m_modeCombo->addItem(tr("Zip volumes any unpacker opens"), 0);
    m_modeCombo->addItem(tr("Sealed (encrypted, only ed3k clients read it)"), 1);
    packForm->addRow(tr("Format:"), m_modeCombo);
    m_passwordEdit = new QLineEdit(packGroup);
    m_passwordEdit->setPlaceholderText(tr("none"));
    m_passwordEdit->setToolTip(tr("Zip volumes only. The password is published with the links, so ed3k clients unpack "
                                  "the file by themselves; it only keeps the hoster from looking inside."));
    packForm->addRow(tr("Archive password:"), m_passwordEdit);
    m_archiverCombo = new QComboBox(packGroup);
    m_archiverCombo->addItem(tr("Built-in zip"), 0);
    m_archiverCombo->addItem(tr("External tool"), 1);
    packForm->addRow(tr("Packer:"), m_archiverCombo);
    m_commandEdit = new QLineEdit(packGroup);
    m_commandEdit->setToolTip(tr("{in} the shared file, {out} the archive path without extension, {dir}, {name}, "
                                 "{part} volume size in bytes, {partMB}, {password} (left out when there is none)."));
    packForm->addRow(tr("Command:"), m_commandEdit);
    settingsLayout->addWidget(packGroup);

    // --- limits ---
    auto* limitGroup = new QGroupBox(tr("Limits"), m_settings);
    auto* limitForm = newForm();
    limitGroup->setLayout(limitForm);
    m_parallelSpin = newSpin(limitGroup, 1, 8);
    limitForm->addRow(tr("Uploads at once:"), m_parallelSpin);
    // upload speed cap: YAML only (ed3kHosterUploadMaxRate), kept as it is
    m_shareSpin = newSpin(limitGroup, 1, 100, tr(" %"));
    m_shareSpin->setToolTip(tr("Kept for hoster uploads while eD2K, ed3k and BitTorrent upload too; they come first. "
                               "When they leave the upload limit idle, hoster uploads take more."));
    limitForm->addRow(tr("Share of the upload limit:"), m_shareSpin);
    m_dayCapSpin = newSpin(limitGroup, 0, 100000, tr(" GB"));
    m_dayCapSpin->setSpecialValueText(tr("no limit"));
    limitForm->addRow(tr("Per day at most:"), m_dayCapSpin);
    m_keepCheck = new QCheckBox(tr("Keep the volumes and share them over ed3k"), limitGroup);
    limitForm->addRow(m_keepCheck);
    m_reuploadCheck = new QCheckBox(tr("Upload again when a link goes dead"), limitGroup);
    limitForm->addRow(m_reuploadCheck);
    m_withdrawCheck = new QCheckBox(tr("Withdraw the links when the file is no longer shared"), limitGroup);
    limitForm->addRow(m_withdrawCheck);
    m_directCheck = new QCheckBox(tr("Skip the bound network interface (VPN)"), limitGroup);
    m_directCheck->setToolTip(tr("Uploads leave directly, not over the interface chosen in Connection. "
                                 "The hoster then sees this computer's own address."));
    limitForm->addRow(m_directCheck);
    settingsLayout->addWidget(limitGroup);

    // --- automatic ---
    m_autoGroup = new QGroupBox(tr("Upload by itself"), m_settings);
    m_autoGroup->setCheckable(true);
    m_autoGroup->setToolTip(tr("Checked every 10 minutes. Files under the anonymous key never go up."));
    auto* autoForm = newForm();
    m_autoGroup->setLayout(autoForm);
    m_autoChosenCheck = new QCheckBox(tr("Files marked \"Keep on hosters\" in Shared Files"), m_autoGroup);
    autoForm->addRow(m_autoChosenCheck);
    m_autoCategoriesEdit = new QLineEdit(m_autoGroup);
    m_autoCategoriesEdit->setPlaceholderText(tr("none"));
    m_autoCategoriesEdit->setToolTip(tr("Category names, separated by ';'. Files in their incoming folders go up."));
    autoForm->addRow(tr("Files of categories:"), m_autoCategoriesEdit);
    m_autoPopularCheck = new QCheckBox(tr("Popular files with few complete sources"), m_autoGroup);
    autoForm->addRow(m_autoPopularCheck);
    m_minRequestsSpin = newSpin(m_autoGroup, 1, 100000);
    autoForm->addRow(tr("Requests at least:"), m_minRequestsSpin);
    m_daysSpin = newSpin(m_autoGroup, 1, 90, tr(" days"));
    autoForm->addRow(tr("Within:"), m_daysSpin);
    m_maxSourcesSpin = newSpin(m_autoGroup, 0, 1000);
    autoForm->addRow(tr("Complete sources at most:"), m_maxSourcesSpin);
    m_minSizeSpin = newSpin(m_autoGroup, 0, 1000000, tr(" MB"));
    autoForm->addRow(tr("Size from:"), m_minSizeSpin);
    m_maxSizeSpin = newSpin(m_autoGroup, 0, 100000, tr(" GB"));
    m_maxSizeSpin->setSpecialValueText(tr("no limit"));
    autoForm->addRow(tr("Size up to:"), m_maxSizeSpin);
    m_minAgeSpin = newSpin(m_autoGroup, 0, 10000, tr(" h"));
    m_minAgeSpin->setToolTip(tr("Files shared for less time wait."));
    autoForm->addRow(tr("Shared for at least:"), m_minAgeSpin);
    m_excludeEdit = new QLineEdit(m_autoGroup);
    m_excludeEdit->setPlaceholderText(tr("*.iso;*sample*"));
    m_excludeEdit->setToolTip(tr("Name patterns with * and ?, separated by ';'."));
    autoForm->addRow(tr("Never names like:"), m_excludeEdit);
    m_maxJobsSpin = newSpin(m_autoGroup, 1, 1000);
    autoForm->addRow(tr("Files per day at most:"), m_maxJobsSpin);
    settingsLayout->addWidget(m_autoGroup);

    layout->addWidget(m_settings);
    layout->addStretch();

    connect(upButton, &QPushButton::clicked, this, [this] { moveHost(-1); });
    connect(downButton, &QPushButton::clicked, this, [this] { moveHost(1); });
    connect(m_hostsList, &QListWidget::itemChanged, this, &Ed3kHosterUploadPage::changed);
    for (QCheckBox* c : {m_enabledCheck, m_keepCheck, m_reuploadCheck, m_withdrawCheck, m_directCheck, m_autoChosenCheck, m_autoPopularCheck})
        connect(c, &QCheckBox::toggled, this, &Ed3kHosterUploadPage::changed);
    connect(m_autoGroup, &QGroupBox::toggled, this, &Ed3kHosterUploadPage::changed);
    for (QSpinBox* s : {m_copiesSpin, m_partSpin, m_parallelSpin, m_shareSpin, m_dayCapSpin, m_minRequestsSpin,
                        m_daysSpin, m_maxSourcesSpin, m_minSizeSpin, m_maxSizeSpin, m_minAgeSpin, m_maxJobsSpin})
        connect(s, &QSpinBox::valueChanged, this, &Ed3kHosterUploadPage::changed);
    for (QLineEdit* e : {m_passwordEdit, m_commandEdit, m_autoCategoriesEdit, m_excludeEdit})
        connect(e, &QLineEdit::textChanged, this, &Ed3kHosterUploadPage::changed);
    for (QComboBox* c : {m_modeCombo, m_archiverCombo})
        connect(c, &QComboBox::currentIndexChanged, this, &Ed3kHosterUploadPage::changed);
    connect(this, &Ed3kHosterUploadPage::changed, this, &Ed3kHosterUploadPage::updateEnabled);
    updateEnabled();
}

void Ed3kHosterUploadPage::load(const QCborMap& prefs)
{
    std::vector<QSignalBlocker> blockers;
    for (QObject* o : findChildren<QObject*>())
        blockers.emplace_back(o);
    blockers.emplace_back(this);
    const Ed3kHosterUploadPrefs d;
    const auto key = [](const char* k) { return QStringLiteral("ed3kHosterUpload") + QLatin1StringView(k); };
    const auto num = [&](const char* k, int fallback) { return int(prefs.value(key(k)).toInteger(fallback)); };
    const auto flag = [&](const char* k, bool fallback) { return prefs.value(key(k)).toBool(fallback); };

    m_enabledCheck->setChecked(flag("Enabled", d.enabled));
    QStringList accounts;
    for (const QCborValue& a : prefs.value(QStringLiteral("ed3kHosterAccounts")).toArray())
        if (const QString host = a.toMap().value(QStringLiteral("host")).toString(); !host.isEmpty() && !accounts.contains(host))
            accounts.append(host);
    fillHosts(accounts, listOf(prefs.value(key("Hosts"))));
    m_copiesSpin->setValue(num("Copies", d.copies));
    m_partSpin->setValue(num("PartSize", d.partSize));
    m_modeCombo->setCurrentIndex(std::max(0, m_modeCombo->findData(num("Mode", d.mode))));
    m_passwordEdit->setText(prefs.value(key("Password")).toString());
    m_archiverCombo->setCurrentIndex(std::max(0, m_archiverCombo->findData(num("Archiver", d.archiver))));
    m_commandEdit->setText(prefs.value(key("ArchiverCommand")).toString(d.archiverCommand));
    m_parallelSpin->setValue(num("MaxParallel", d.maxParallel));
    m_shareSpin->setValue(num("RateShare", d.rateShare));
    m_dayCapSpin->setValue(num("DayCap", d.dayCapGB));
    m_keepCheck->setChecked(flag("KeepVolumes", d.keepVolumes));
    m_reuploadCheck->setChecked(flag("Reupload", d.reupload));
    m_withdrawCheck->setChecked(flag("Withdraw", d.withdraw));
    m_directCheck->setChecked(flag("Direct", d.direct));
    m_autoGroup->setChecked(flag("Auto", d.autoUpload));
    m_autoChosenCheck->setChecked(flag("AutoChosen", d.autoChosen));
    m_autoCategoriesEdit->setText(listOf(prefs.value(key("AutoCategories"))).join(QStringLiteral("; ")));
    m_autoPopularCheck->setChecked(flag("AutoPopular", d.autoPopular));
    m_minRequestsSpin->setValue(num("AutoMinRequests", d.autoMinRequests));
    m_daysSpin->setValue(num("AutoDays", d.autoDays));
    m_maxSourcesSpin->setValue(num("AutoMaxSources", d.autoMaxSources));
    m_minSizeSpin->setValue(num("AutoMinSize", d.autoMinSizeMB));
    m_maxSizeSpin->setValue(num("AutoMaxSize", d.autoMaxSizeGB));
    m_minAgeSpin->setValue(num("AutoMinAge", d.autoMinAgeHours));
    m_excludeEdit->setText(prefs.value(key("AutoExclude")).toString());
    m_maxJobsSpin->setValue(num("AutoMaxJobs", d.autoMaxJobs));
    blockers.clear();
    updateEnabled();
}

void Ed3kHosterUploadPage::appendTo(Ipc::IpcMessage& req) const
{
    const auto put = [&req](const char* k, const QCborValue& v) {
        req.append(QStringLiteral("ed3kHosterUpload") + QLatin1StringView(k));
        req.append(v);
    };
    const auto strings = [](const QStringList& l) { return QCborArray::fromStringList(l); };
    put("Enabled", m_enabledCheck->isChecked());
    put("Hosts", strings(chosenHosts()));
    put("Copies", m_copiesSpin->value());
    put("PartSize", m_partSpin->value());
    put("Mode", m_modeCombo->currentData().toInt());
    put("Password", m_passwordEdit->text());
    put("Archiver", m_archiverCombo->currentData().toInt());
    put("ArchiverCommand", m_commandEdit->text().trimmed());
    put("MaxParallel", m_parallelSpin->value());
    put("RateShare", m_shareSpin->value());
    put("DayCap", m_dayCapSpin->value());
    put("KeepVolumes", m_keepCheck->isChecked());
    put("Reupload", m_reuploadCheck->isChecked());
    put("Withdraw", m_withdrawCheck->isChecked());
    put("Direct", m_directCheck->isChecked());
    put("Auto", m_autoGroup->isChecked());
    put("AutoChosen", m_autoChosenCheck->isChecked());
    put("AutoCategories", strings(splitList(m_autoCategoriesEdit->text())));
    put("AutoPopular", m_autoPopularCheck->isChecked());
    put("AutoMinRequests", m_minRequestsSpin->value());
    put("AutoDays", m_daysSpin->value());
    put("AutoMaxSources", m_maxSourcesSpin->value());
    put("AutoMinSize", m_minSizeSpin->value());
    put("AutoMaxSize", m_maxSizeSpin->value());
    put("AutoMinAge", m_minAgeSpin->value());
    put("AutoExclude", m_excludeEdit->text().trimmed());
    put("AutoMaxJobs", m_maxJobsSpin->value());
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kHosterUploadPage::updateEnabled()
{
    m_settings->setEnabled(m_enabledCheck->isChecked());
    const bool plain = m_modeCombo->currentData().toInt() == 0;
    m_passwordEdit->setEnabled(plain);
    m_archiverCombo->setEnabled(plain);
    m_commandEdit->setEnabled(plain && m_archiverCombo->currentData().toInt() == 1);
    const bool popular = m_autoPopularCheck->isChecked();
    for (QWidget* w : std::initializer_list<QWidget*>{m_minRequestsSpin, m_daysSpin, m_maxSourcesSpin})
        w->setEnabled(popular);
}

void Ed3kHosterUploadPage::fillHosts(const QStringList& accounts, const QStringList& chosen)
{
    m_hostsList->clear();
    // chosen first, in their order; then the other accounts
    QStringList order;
    for (const QString& h : chosen)
        if (accounts.contains(h) && !order.contains(h))
            order.append(h);
    for (const QString& h : accounts)
        if (!order.contains(h))
            order.append(h);
    for (const QString& h : order) {
        auto* item = new QListWidgetItem(h, m_hostsList);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(chosen.contains(h) ? Qt::Checked : Qt::Unchecked);
    }
    if (order.isEmpty()) {
        auto* item = new QListWidgetItem(tr("No hoster account yet: add one under Options › ed3k › Hoster."), m_hostsList);
        item->setFlags(Qt::NoItemFlags);
    }
}

QStringList Ed3kHosterUploadPage::chosenHosts() const
{
    QStringList out;
    for (int i = 0; i < m_hostsList->count(); ++i)
        if (const QListWidgetItem* item = m_hostsList->item(i); item->flags() != Qt::NoItemFlags && item->checkState() == Qt::Checked)
            out.append(item->text());
    return out;
}

void Ed3kHosterUploadPage::moveHost(int delta)
{
    const int row = m_hostsList->currentRow();
    const int to = row + delta;
    if (row < 0 || to < 0 || to >= m_hostsList->count())
        return;
    QListWidgetItem* item = m_hostsList->takeItem(row);
    m_hostsList->insertItem(to, item);
    m_hostsList->setCurrentRow(to);
    emit changed();
}

} // namespace eMule

#endif // EMULE_HAVE_HOSTER_UPLOAD
