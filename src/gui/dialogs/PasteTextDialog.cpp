#include "pch.h"
#include "dialogs/PasteTextDialog.h"

#include "app/SkinIcons.h"
#include "controls/UsenetQueueModel.h"

#include "utils/DialogSizing.h"
#include "utils/FileDialogs.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace eMule {

PasteTextDialog::PasteTextDialog(const Chrome& chrome, QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_acceptText(chrome.acceptText)
    , m_readOnlyText(chrome.readOnlyText)
{
    setWindowTitle(chrome.title);
    if (!chrome.iconPath.isEmpty())
        setWindowIcon(skinIcon(chrome.iconPath));

    auto* layout = new QVBoxLayout(this);

    m_label = new QLabel(chrome.label, this);
    layout->addWidget(m_label);

    m_edit = new QPlainTextEdit(this);
    m_edit->setPlaceholderText(chrome.placeholder);
    m_edit->setReadOnly(chrome.readOnlyText);
    m_label->setBuddy(m_edit);   // & mnemonic in the label (MFC "eD&2K Links:")
    layout->addWidget(m_edit);

    if (!chrome.passwordLabel.isEmpty()) {
        auto* pwRow = new QHBoxLayout;
        pwRow->addWidget(new QLabel(chrome.passwordLabel, this));
        m_password = new QLineEdit(this);
        m_password->setEchoMode(QLineEdit::Password);
        m_password->setPlaceholderText(tr("optional"));
        pwRow->addWidget(m_password, 1);
        layout->addLayout(pwRow);
    }

    if (!chrome.queueCategories.isEmpty()) {
        // One row, three choices, all optional — the release queues exactly as it
        // used to if the user touches none of them. The category box carries the
        // *index* as item data, the way every other category combo in the app
        // does, because the names are the user's and may repeat.
        auto* queueRow = new QHBoxLayout;

        queueRow->addWidget(new QLabel(tr("Category:"), this));
        m_category = new QComboBox(this);
        fillCategories(chrome.queueCategories, bool(chrome.newCategory));
        if (chrome.newCategory) {
            // "New..." (data -1): ask, then pick the new one; cancelled keeps the old pick
            connect(m_category, &QComboBox::activated, this, [this, newCategory = chrome.newCategory](int row) {
                if (m_category->itemData(row).toInt() >= 0) {
                    m_categoryPicked = row;
                    return;
                }
                m_category->setCurrentIndex(m_categoryPicked);
                const QPointer<PasteTextDialog> self(this);
                newCategory([self](int index, const QStringList& names) {
                    if (!self || !self->m_category)
                        return;
                    self->fillCategories(names, true);
                    self->setQueueCategory(index);
                });
            });
        }
        queueRow->addWidget(m_category, 1);

        if (!chrome.categoryOnly) {
            queueRow->addWidget(new QLabel(tr("Priority:"), this));
            m_priority = new QComboBox(this);
            for (const int level : kUsenetPriorityLevels)
                m_priority->addItem(usenetPriorityName(level), level);
            m_priority->setCurrentIndex(m_priority->findData(0));
            queueRow->addWidget(m_priority);

            m_paused = new QCheckBox(tr("Start paused"), this);
            queueRow->addWidget(m_paused);
        }

        layout->addLayout(queueRow);
    }

    if (!chrome.savePathLabel.isEmpty()) {
        auto* pathRow = new QHBoxLayout;
        pathRow->addWidget(new QLabel(chrome.savePathLabel, this));
        m_savePath = new QLineEdit(this);
        m_savePath->setPlaceholderText(chrome.queueCategories.isEmpty()
                                           ? tr("default download folder")
                                           : tr("category's folder, else the default download folder"));
        pathRow->addWidget(m_savePath, 1);
        m_savePathBrowse = new QPushButton(tr("Browse…"), this);
        connect(m_savePathBrowse, &QPushButton::clicked, this, [this] {
            const QString dir = FileDialogs::folder(
                this,
                QStringLiteral("saveTo") + QString::fromLatin1(metaObject()->className()).section(QStringLiteral("::"), -1),
                tr("Save to"), m_savePath->text());
            if (!dir.isEmpty())
                m_savePath->setText(QDir::toNativeSeparators(dir));
        });
        pathRow->addWidget(m_savePathBrowse);
        layout->addLayout(pathRow);
    }

    if (chrome.pausedOption && !m_paused) {
        m_paused = new QCheckBox(tr("Start paused"), this);
        layout->addWidget(m_paused);
    }
    for (const QString& optionLabel : chrome.optionLabels) {
        m_options.append(new QCheckBox(optionLabel, this));
        layout->addWidget(m_options.back());
    }

    auto* btnLayout = new QHBoxLayout;
    m_buttonRow = btnLayout;
    btnLayout->addStretch();

    m_acceptBtn = new QPushButton(chrome.acceptText, this);
    m_acceptBtn->setDefault(true);
    // A read-only box is a list the caller filled in, so there is nothing for
    // the user to type and nothing to wait for.
    m_acceptBtn->setEnabled(chrome.readOnlyText);

    auto* cancelBtn = new QPushButton(tr("Cancel"), this);
    // Accept/Cancel in the platform's order
    auto* acceptCancel = new QDialogButtonBox(this);
    acceptCancel->addButton(m_acceptBtn, QDialogButtonBox::AcceptRole);
    acceptCancel->addButton(cancelBtn, QDialogButtonBox::RejectRole);
    btnLayout->addWidget(acceptCancel);

    layout->addLayout(btnLayout);

    connect(m_edit, &QPlainTextEdit::textChanged, this, [this] {
        m_acceptBtn->setEnabled(!m_edit->toPlainText().trimmed().isEmpty());
    });
    if (m_password) {
        // Enter in the password field submits, the way it does in the box.
        connect(m_password, &QLineEdit::returnPressed, this, [this] {
            if (m_acceptBtn->isEnabled())
                onAccepted();
        });
    }
    connect(m_acceptBtn, &QPushButton::clicked, this, [this] { onAccepted(); });
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);

    DialogSizing::applySize(this, {}, chrome.defaultSize, DialogSizing::Fit::Layout);
}

QPushButton* PasteTextDialog::addActionButton(const QString& text)
{
    // Ahead of the stretch, so it sits apart from the answer buttons.
    auto* button = new QPushButton(text, this);
    m_buttonRow->insertWidget(0, button);
    return button;
}

void PasteTextDialog::replaceTextBox(QWidget* widget)
{
    auto* box = qobject_cast<QVBoxLayout*>(layout());
    const int at = box->indexOf(m_edit);
    m_edit->hide();
    box->insertWidget(at, widget, 1);
    m_label->setBuddy(widget);
}

void PasteTextDialog::setBoxLabel(const QString& text)
{
    m_label->setText(text);
}

QString PasteTextDialog::text() const
{
    return m_edit->toPlainText().trimmed();
}

QString PasteTextDialog::password() const
{
    return m_password ? m_password->text() : QString();
}

int PasteTextDialog::queueCategory() const
{
    return m_category ? qMax(0, m_category->currentData().toInt()) : 0;
}

int PasteTextDialog::queuePriority() const
{
    return m_priority ? m_priority->currentData().toInt() : 0;
}

bool PasteTextDialog::queuePaused() const
{
    return m_paused && m_paused->isChecked();
}

void PasteTextDialog::setQueueCategory(int category)
{
    if (const int at = m_category && category >= 0 ? m_category->findData(category) : -1; at >= 0) {
        m_category->setCurrentIndex(at);
        m_categoryPicked = at;
    }
}

void PasteTextDialog::setQueuePaused(bool paused)
{
    if (m_paused)
        m_paused->setChecked(paused);
}

std::optional<bool> PasteTextDialog::option(int index) const
{
    const QCheckBox* box = m_options.value(index);
    if (!box || !box->isEnabled())
        return std::nullopt;
    return box->isChecked();
}

void PasteTextDialog::setOption(int index, bool checked, bool enabled, const QString& toolTip)
{
    QCheckBox* box = m_options.value(index);
    if (!box)
        return;
    box->setChecked(checked);
    box->setEnabled(enabled);
    box->setToolTip(toolTip);
}

QString PasteTextDialog::savePath() const
{
    return m_savePath ? QDir::fromNativeSeparators(m_savePath->text().trimmed()) : QString();
}

void PasteTextDialog::setSavePathBrowsable(bool browsable)
{
    if (m_savePathBrowse)
        m_savePathBrowse->setVisible(browsable);
}

QStringList PasteTextDialog::lines() const
{
    QStringList out;
    const auto raw = m_edit->toPlainText().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString& line : raw) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty())
            out.append(trimmed);
    }
    return out;
}

void PasteTextDialog::setLines(const QStringList& lines)
{
    m_edit->setPlainText(lines.join(QLatin1Char('\n')));
}

void PasteTextDialog::prefill(const QStringList& links)
{
    if (!links.isEmpty() && m_edit->toPlainText().trimmed().isEmpty()) {
        setLines(links);
        m_edit->selectAll();   // typing replaces it
    }
}

void PasteTextDialog::setBusy(bool busy)
{
    m_edit->setReadOnly(busy || m_readOnlyText);
    if (m_password)
        m_password->setEnabled(!busy);
    if (m_savePath)
        m_savePath->setEnabled(!busy);
    m_acceptBtn->setEnabled(!busy
                            && (m_readOnlyText || !m_edit->toPlainText().trimmed().isEmpty()));
    m_acceptBtn->setText(busy ? tr("Working…") : m_acceptText);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void PasteTextDialog::fillCategories(const QStringList& names, bool offerNew)
{
    const QSignalBlocker block(m_category);
    m_category->clear();
    for (int i = 0; i < names.size(); ++i)
        m_category->addItem(names.at(i), i);
    if (offerNew)
        m_category->addItem(tr("New..."), -1);
    m_category->setCurrentIndex(0);
    m_categoryPicked = 0;
}

} // namespace eMule
