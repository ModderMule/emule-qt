#include "pch.h"
/// @file UploadsPage.cpp
/// @brief Options > Advanced > Uploads — implementation.

#include "dialogs/UploadsPage.h"

#include "IpcMessage.h"
#include "transfer/PowerShareMode.h"

#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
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

} // namespace

UploadsPage::UploadsPage(QWidget* parent)
    : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);

    // --- PowerShare ---
    auto* group = new QGroupBox(tr("PowerShare (eD2K and ed3k)"), this);
    auto* groupLayout = new QVBoxLayout(group);
    auto* hint = new QLabel(tr("Whoever asks for a PowerShare file is served ahead of the normal upload queue, "
                               "only friend slots and, on ed3k, users paying with credits come first. Meant for releases few others have; with it on "
                               "for all files nobody gains anything."), group);
    hint->setWordWrap(true);
    groupLayout->addWidget(hint);

    auto* form = newForm();
    m_modeCombo = new QComboBox(group);
    m_modeCombo->addItem(tr("Off"), static_cast<int>(PowerShareMode::Off));
    m_modeCombo->addItem(tr("On"), static_cast<int>(PowerShareMode::On));
    m_modeCombo->addItem(tr("Automatic"), static_cast<int>(PowerShareMode::Auto));
    m_modeCombo->setToolTip(tr("For all shared files without a mode of their own. Choose the mode of single files "
                               "in the Shared Files list: right-click > PowerShare."));
    form->addRow(tr("All shared files:"), m_modeCombo);
    m_slotsSpin = new QSpinBox(group);
    m_slotsSpin->setRange(10, 100);
    m_slotsSpin->setSuffix(tr(" %"));
    m_slotsSpin->setToolTip(tr("While others wait, one upload slot always stays for them."));
    form->addRow(tr("Upload slots at most:"), m_slotsSpin);
    groupLayout->addLayout(form);
    layout->addWidget(group);

    // --- Automatic ---
    auto* autoGroup = new QGroupBox(tr("Automatic PowerShare"), this);
    auto* autoLayout = new QVBoxLayout(autoGroup);
    auto* autoHint = new QLabel(tr("Complete sources are estimated from what requesters, the connected server, Kad and "
                                   "ed3k report. These are asked for the file's hash at most every 12 hours, only "
                                   "while someone waits for the file. If nothing is known, only the uploaded copies "
                                   "count."), autoGroup);
    autoHint->setWordWrap(true);
    autoLayout->addWidget(autoHint);
    auto* autoForm = newForm();
    m_onSpin = new QSpinBox(autoGroup);
    m_onSpin->setRange(1, 500);
    m_onSpin->setToolTip(tr("Complete sources, this computer included."));
    autoForm->addRow(tr("On at complete sources up to:"), m_onSpin);
    m_offSpin = new QSpinBox(autoGroup);
    m_offSpin->setRange(2, 1000);
    m_offSpin->setToolTip(tr("Between the two limits PowerShare stays as it is, so it does not flip back and forth."));
    autoForm->addRow(tr("Off at complete sources from:"), m_offSpin);
    m_copiesSpin = new QSpinBox(autoGroup);
    m_copiesSpin->setRange(0, 1000);
    m_copiesSpin->setSpecialValueText(tr("never"));
    m_copiesSpin->setToolTip(tr("All-time uploaded bytes divided by the file size. With \"never\", files whose complete "
                                "sources are unknown get no PowerShare."));
    autoForm->addRow(tr("Off after uploading copies:"), m_copiesSpin);
    m_keywordsEdit = new QLineEdit(autoGroup);
    m_keywordsEdit->setMaxLength(2048);
    m_keywordsEdit->setPlaceholderText(tr("all files"));
    m_keywordsEdit->setToolTip(tr("Separated by commas. Only files with at least one of them in the name get automatic "
                                  "PowerShare, upper and lower case are the same. Files set to On by hand do not need one."));
    autoForm->addRow(tr("Only files containing:"), m_keywordsEdit);
    autoLayout->addLayout(autoForm);
    layout->addWidget(autoGroup);
    layout->addStretch();

    connect(m_onSpin, &QSpinBox::valueChanged, this, &UploadsPage::syncLimits);
    for (QSpinBox* spin : {m_onSpin, m_offSpin, m_copiesSpin, m_slotsSpin})
        connect(spin, &QSpinBox::valueChanged, this, &UploadsPage::changed);
    connect(m_keywordsEdit, &QLineEdit::textChanged, this, &UploadsPage::changed);
    connect(m_modeCombo, &QComboBox::currentIndexChanged, this, &UploadsPage::changed);
}

void UploadsPage::load(const QCborMap& prefs)
{
    std::vector<QSignalBlocker> blockers;
    for (QObject* o : std::initializer_list<QObject*>{m_modeCombo, m_onSpin, m_offSpin, m_copiesSpin, m_slotsSpin,
                                                          m_keywordsEdit})
        blockers.emplace_back(o);
    const auto number = [&prefs](QLatin1StringView key, int fallback) {
        return static_cast<int>(prefs.value(key).toInteger(fallback));
    };
    m_modeCombo->setCurrentIndex(std::max(0, m_modeCombo->findData(number(QLatin1StringView("powerShareMode"), 0))));
    m_onSpin->setValue(number(QLatin1StringView("powerShareOnSources"), 2));
    syncLimits();
    m_offSpin->setValue(number(QLatin1StringView("powerShareOffSources"), 5));
    m_copiesSpin->setValue(number(QLatin1StringView("powerShareStopCopies"), 3));
    m_slotsSpin->setValue(number(QLatin1StringView("powerShareSlotPercent"), 75));
    m_keywordsEdit->setText(prefs.value(QLatin1StringView("powerShareKeywords")).toString());
}

void UploadsPage::appendTo(Ipc::IpcMessage& req) const
{
    const auto put = [&req](const char* key, int value) {
        req.append(QString::fromLatin1(key));
        req.append(static_cast<qint64>(value));
    };
    put("powerShareMode", m_modeCombo->currentData().toInt());
    put("powerShareOnSources", m_onSpin->value());
    put("powerShareOffSources", m_offSpin->value());
    put("powerShareStopCopies", m_copiesSpin->value());
    put("powerShareSlotPercent", m_slotsSpin->value());
    req.append(QStringLiteral("powerShareKeywords"));
    req.append(m_keywordsEdit->text());
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void UploadsPage::syncLimits()
{
    m_offSpin->setMinimum(m_onSpin->value() + 1);
}

} // namespace eMule
