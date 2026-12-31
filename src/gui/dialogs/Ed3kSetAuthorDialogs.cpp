#include "pch.h"
/// @file Ed3kSetAuthorDialogs.cpp
/// @brief Sets with several authors — implementation.

#include "dialogs/Ed3kSetAuthorDialogs.h"

#include "utils/DialogSizing.h"
#include "utils/FileDialogs.h"

#include <QApplication>
#include <QCborArray>
#include <QCheckBox>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

namespace eMule {

namespace {

constexpr qint64 kMiB = 1024 * 1024;

QSpinBox* mibBox()
{
    auto* b = new QSpinBox;
    b->setRange(0, 1024 * 1024);   // up to 1 TiB
    b->setSuffix(QStringLiteral(" MiB"));
    b->setSpecialValueText(Ed3kSetRulesDialog::tr("no limit"));
    return b;
}

QSpinBox* countBox()
{
    auto* b = new QSpinBox;
    b->setRange(0, 1'000'000);
    b->setSpecialValueText(Ed3kSetRulesDialog::tr("no limit"));
    return b;
}

QString cell(const QTableWidget* t, int row, int col)
{
    const QTableWidgetItem* i = t->item(row, col);
    return i ? i->text().trimmed() : QString();
}

qint64 mibCell(const QTableWidget* t, int row, int col)
{
    return std::max<qint64>(0, cell(t, row, col).toLongLong()) * kMiB;
}

void setCell(QTableWidget* t, int row, int col, const QString& text)
{
    t->setItem(row, col, new QTableWidgetItem(text));
}

/// a table with Add / Remove below it
QWidget* tableWithButtons(QTableWidget* t, const std::function<void()>& add)
{
    auto* w = new QWidget;
    auto* l = new QVBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    t->horizontalHeader()->setStretchLastSection(true);
    t->verticalHeader()->setVisible(false);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    l->addWidget(t, 1);
    auto* row = new QHBoxLayout;
    row->addStretch();
    auto* addBtn = new QPushButton(Ed3kSetRulesDialog::tr("Add"));
    QObject::connect(addBtn, &QPushButton::clicked, w, add);
    row->addWidget(addBtn);
    auto* removeBtn = new QPushButton(Ed3kSetRulesDialog::tr("Remove"));
    QObject::connect(removeBtn, &QPushButton::clicked, w, [t] {
        for (int r = t->rowCount() - 1; r >= 0; --r)
            if (t->selectionModel()->isRowSelected(r, {}))
                t->removeRow(r);
    });
    row->addWidget(removeBtn);
    l->addLayout(row);
    return w;
}

QDialogButtonBox* okCancel(QDialog* dlg)
{
    auto* box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(box, &QDialogButtonBox::accepted, dlg, &QDialog::accept);
    QObject::connect(box, &QDialogButtonBox::rejected, dlg, &QDialog::reject);
    return box;
}

} // namespace

// -- Ed3kSetRulesDialog --------------------------------------------------------

Ed3kSetRulesDialog::Ed3kSetRulesDialog(const QCborMap& open, const QString& title, QWidget* parent)
    : RememberedSizeDialog(parent)
{
    setWindowTitle(tr("Visitor Parts of \"%1\"").arg(title));
    auto* layout = new QVBoxLayout(this);
    m_enabled = new QCheckBox(tr("Others may add parts to this folder"));
    layout->addWidget(m_enabled);
    auto* note = new QLabel(tr("Each author publishes their part under their own key; followers see it below the folder "
                               "named here. Authors you ban or limit lose their parts with the next version."));
    note->setWordWrap(true);
    layout->addWidget(note);

    m_body = new QWidget;
    auto* body = new QVBoxLayout(m_body);
    body->setContentsMargins(0, 0, 0, 0);
    auto* form = new QFormLayout;
    m_dir = new QLineEdit(open.value(QStringLiteral("dir")).toString());
    m_dir->setPlaceholderText(tr("e.g. guestbook"));
    form->addRow(tr("Folder of the parts:"), m_dir);
    m_maxSize = mibBox();
    m_maxSize->setValue(int(open.value(QStringLiteral("maxSize")).toInteger() / kMiB));
    form->addRow(tr("Size per part:"), m_maxSize);
    m_maxFiles = countBox();
    m_maxFiles->setValue(int(open.value(QStringLiteral("maxFiles")).toInteger()));
    form->addRow(tr("Files per part:"), m_maxFiles);
    body->addLayout(form);

    // §3.2: with issuers, only certified authors post (their own limits)
    auto* issuerGroup = new QGroupBox(tr("Issuers (empty: anyone may post)"));
    auto* il = new QVBoxLayout(issuerGroup);
    m_issuers = new QTableWidget(0, 4);
    m_issuers->setHorizontalHeaderLabels({tr("Issuer Key"), tr("Name"), tr("Size (MiB)"), tr("Files")});
    for (const auto& v : open.value(QStringLiteral("issuers")).toArray()) {
        const QCborMap i = v.toMap();
        const int r = m_issuers->rowCount();
        m_issuers->insertRow(r);
        setCell(m_issuers, r, 0, i.value(QStringLiteral("key")).toString());
        setCell(m_issuers, r, 1, i.value(QStringLiteral("name")).toString());
        setCell(m_issuers, r, 2, QString::number(i.value(QStringLiteral("maxSize")).toInteger() / kMiB));
        setCell(m_issuers, r, 3, QString::number(i.value(QStringLiteral("maxFiles")).toInteger()));
    }
    il->addWidget(tableWithButtons(m_issuers, [this] {
        const int r = m_issuers->rowCount();
        m_issuers->insertRow(r);
        for (int c = 0; c < 4; ++c)
            setCell(m_issuers, r, c, c >= 2 ? QStringLiteral("0") : QString());
        m_issuers->editItem(m_issuers->item(r, 0));
    }));
    body->addWidget(issuerGroup, 1);

    // §3.1 Change: a ban, older versions refused, other limits for one author
    auto* changeGroup = new QGroupBox(tr("Authors (bans and limits)"));
    auto* cl = new QVBoxLayout(changeGroup);
    m_changes = new QTableWidget(0, 5);
    m_changes->setHorizontalHeaderLabels({tr("Node ID"), tr("Banned"), tr("Refuse Versions Below"), tr("Size (MiB)"), tr("Files")});
    const auto addChange = [this](const QCborMap& c) {
        const int r = m_changes->rowCount();
        m_changes->insertRow(r);
        setCell(m_changes, r, 0, c.value(QStringLiteral("author")).toString());
        auto* banned = new QTableWidgetItem;
        banned->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable | Qt::ItemIsSelectable);
        banned->setCheckState(c.value(QStringLiteral("banned")).toBool() ? Qt::Checked : Qt::Unchecked);
        m_changes->setItem(r, 1, banned);
        setCell(m_changes, r, 2, QString::number(c.value(QStringLiteral("below")).toInteger()));
        setCell(m_changes, r, 3, QString::number(c.value(QStringLiteral("maxSize")).toInteger() / kMiB));
        setCell(m_changes, r, 4, QString::number(c.value(QStringLiteral("maxFiles")).toInteger()));
    };
    for (const auto& v : open.value(QStringLiteral("changes")).toArray())
        addChange(v.toMap());
    cl->addWidget(tableWithButtons(m_changes, [this, addChange] {
        addChange(QCborMap{});
        m_changes->editItem(m_changes->item(m_changes->rowCount() - 1, 0));
    }));
    body->addWidget(changeGroup, 1);
    layout->addWidget(m_body, 1);

    layout->addWidget(okCancel(this));
    m_enabled->setChecked(!open.value(QStringLiteral("dir")).toString().isEmpty());
    connect(m_enabled, &QCheckBox::toggled, this, &Ed3kSetRulesDialog::onEnabled);
    onEnabled();
    DialogSizing::applySize(this, {}, QSize(640, 560), DialogSizing::Fit::Layout);
}

QCborMap Ed3kSetRulesDialog::rules() const
{
    if (!m_enabled->isChecked())
        return {};
    QCborArray issuers;
    for (int r = 0; r < m_issuers->rowCount(); ++r)
        if (!cell(m_issuers, r, 0).isEmpty())
            issuers.append(QCborMap{{QStringLiteral("key"), cell(m_issuers, r, 0)},
                                    {QStringLiteral("name"), cell(m_issuers, r, 1)},
                                    {QStringLiteral("maxSize"), mibCell(m_issuers, r, 2)},
                                    {QStringLiteral("maxFiles"), std::max<qint64>(0, cell(m_issuers, r, 3).toLongLong())}});
    QCborArray changes;
    for (int r = 0; r < m_changes->rowCount(); ++r)
        if (!cell(m_changes, r, 0).isEmpty())
            changes.append(QCborMap{{QStringLiteral("author"), cell(m_changes, r, 0)},
                                    {QStringLiteral("banned"), m_changes->item(r, 1) && m_changes->item(r, 1)->checkState() == Qt::Checked},
                                    {QStringLiteral("below"), std::max<qint64>(0, cell(m_changes, r, 2).toLongLong())},
                                    {QStringLiteral("maxSize"), mibCell(m_changes, r, 3)},
                                    {QStringLiteral("maxFiles"), std::max<qint64>(0, cell(m_changes, r, 4).toLongLong())}});
    return QCborMap{{QStringLiteral("dir"), m_dir->text().trimmed()},
                    {QStringLiteral("maxSize"), qint64(m_maxSize->value()) * kMiB},
                    {QStringLiteral("maxFiles"), qint64(m_maxFiles->value())},
                    {QStringLiteral("issuers"), issuers},
                    {QStringLiteral("changes"), changes}};
}

std::optional<QCborMap> Ed3kSetRulesDialog::ask(QWidget* parent, const QCborMap& open, const QString& title)
{
    Ed3kSetRulesDialog dlg(open, title, parent);
    if (dlg.exec() != QDialog::Accepted)
        return std::nullopt;
    return dlg.rules();
}

void Ed3kSetRulesDialog::accept()
{
    if (m_enabled->isChecked() && m_dir->text().trimmed().isEmpty()) {
        QMessageBox::warning(this, windowTitle(), tr("Please name the folder of the parts."));
        return;
    }
    RememberedSizeDialog::accept();
}

void Ed3kSetRulesDialog::onEnabled()
{
    m_body->setEnabled(m_enabled->isChecked());
}

// -- Ed3kSetMountDialog ------------------------------------------------------

Ed3kSetMountDialog::Ed3kSetMountDialog(QWidget* parent)
    : FitDialog(parent)
{
    setWindowTitle(tr("Hand Over Folder"));
    auto* layout = new QVBoxLayout(this);
    auto* note = new QLabel(tr("A subfolder of this folder shows another author's ed3k folder: whatever they publish there "
                               "appears in yours. Download theirs first; the version you hold is named."));
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* form = new QFormLayout;
    m_path = new QLineEdit;
    m_path->setPlaceholderText(tr("e.g. music/live"));
    form->addRow(tr("Folder:"), m_path);
    m_link = new QLineEdit;
    m_link->setPlaceholderText(QStringLiteral("ed3k:set?key=…&id=…"));
    form->addRow(tr("Link of their ed3k folder:"), m_link);
    m_maxSize = mibBox();
    form->addRow(tr("Size limit:"), m_maxSize);
    m_maxFiles = countBox();
    form->addRow(tr("File limit:"), m_maxFiles);
    layout->addLayout(form);
    layout->addWidget(okCancel(this));
    DialogSizing::applySize(this, {}, QSize(520, 220), DialogSizing::Fit::Layout);
}

std::optional<QCborMap> Ed3kSetMountDialog::ask(QWidget* parent)
{
    Ed3kSetMountDialog dlg(parent);
    if (dlg.exec() != QDialog::Accepted)
        return std::nullopt;
    return QCborMap{{QStringLiteral("path"), dlg.m_path->text().trimmed()},
                    {QStringLiteral("link"), dlg.m_link->text().trimmed()},
                    {QStringLiteral("maxSize"), qint64(dlg.m_maxSize->value()) * kMiB},
                    {QStringLiteral("maxFiles"), qint64(dlg.m_maxFiles->value())}};
}

// -- Ed3kIssueCertDialog -------------------------------------------------------

Ed3kIssueCertDialog::Ed3kIssueCertDialog(QWidget* parent)
    : FitDialog(parent)
{
    setWindowTitle(tr("Issue Certificate"));
    auto* layout = new QVBoxLayout(this);
    auto* note = new QLabel(tr("A certificate lets the author post parts to ed3k folders that name your issuer key. "
                               "The author sends you the key of their part."));
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* form = new QFormLayout;
    m_author = new QLineEdit;
    form->addRow(tr("Author key:"), m_author);
    m_name = new QLineEdit;
    m_name->setMaxLength(64);
    form->addRow(tr("Name:"), m_name);
    m_days = new QSpinBox;
    m_days->setRange(0, 3650);
    m_days->setValue(365);
    m_days->setSuffix(tr(" days"));
    m_days->setSpecialValueText(tr("no end"));
    form->addRow(tr("Valid for:"), m_days);
    layout->addLayout(form);
    layout->addWidget(okCancel(this));
    DialogSizing::applySize(this, {}, QSize(520, 200), DialogSizing::Fit::Layout);
}

std::optional<QCborMap> Ed3kIssueCertDialog::ask(QWidget* parent)
{
    Ed3kIssueCertDialog dlg(parent);
    if (dlg.exec() != QDialog::Accepted)
        return std::nullopt;
    return QCborMap{{QStringLiteral("authorKey"), dlg.m_author->text().trimmed()},
                    {QStringLiteral("name"), dlg.m_name->text().trimmed()},
                    {QStringLiteral("days"), qint64(dlg.m_days->value())}};
}

// -- Ed3kJoinCoOwnerDialog -----------------------------------------------------

Ed3kJoinCoOwnerDialog::Ed3kJoinCoOwnerDialog(const QString& coOwnerKey, QWidget* parent)
    : FitDialog(parent)
{
    setWindowTitle(tr("Join as Co-owner"));
    auto* layout = new QVBoxLayout(this);
    auto* note = new QLabel(tr("Send your co-owner key to the owner of the folder. Their invitation names it; "
                               "with it you publish new versions of their ed3k folder from a folder here."));
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* form = new QFormLayout;
    auto* keyRow = new QHBoxLayout;
    auto* key = new QLineEdit(coOwnerKey);
    key->setReadOnly(true);
    keyRow->addWidget(key, 1);
    auto* copy = new QPushButton(tr("Copy"));
    connect(copy, &QPushButton::clicked, this, [coOwnerKey] { QApplication::clipboard()->setText(coOwnerKey); });
    keyRow->addWidget(copy);
    form->addRow(tr("Your co-owner key:"), keyRow);
    m_invite = new QLineEdit;
    m_invite->setPlaceholderText(QStringLiteral("ed3kgrant:…"));
    form->addRow(tr("Invitation:"), m_invite);
    m_title = new QLineEdit;
    form->addRow(tr("Title:"), m_title);
    auto* folderRow = new QHBoxLayout;
    m_folder = new QLineEdit;
    m_folder->setToolTip(tr("A folder on the computer of the core"));
    folderRow->addWidget(m_folder, 1);
    auto* browse = new QPushButton(tr("Browse..."));
    connect(browse, &QPushButton::clicked, this, [this] {
        const QString dir = FileDialogs::folder(
            this, QStringLiteral("ed3kSetPublish"), tr("Folder to Publish"), m_folder->text());
        if (!dir.isEmpty())
            m_folder->setText(dir);
    });
    folderRow->addWidget(browse);
    form->addRow(tr("Folder:"), folderRow);
    layout->addLayout(form);
    layout->addWidget(okCancel(this));
    DialogSizing::applySize(this, {}, QSize(560, 240), DialogSizing::Fit::Layout);
}

std::optional<QCborMap> Ed3kJoinCoOwnerDialog::ask(QWidget* parent, const QString& coOwnerKey)
{
    Ed3kJoinCoOwnerDialog dlg(coOwnerKey, parent);
    if (dlg.exec() != QDialog::Accepted)
        return std::nullopt;
    return QCborMap{{QStringLiteral("invite"), dlg.m_invite->text().trimmed()},
                    {QStringLiteral("title"), dlg.m_title->text().trimmed()},
                    {QStringLiteral("folder"), dlg.m_folder->text().trimmed()}};
}

void Ed3kJoinCoOwnerDialog::accept()
{
    if (m_invite->text().trimmed().isEmpty() || m_folder->text().trimmed().isEmpty()) {
        QMessageBox::warning(this, windowTitle(), tr("Please paste the invitation and choose a folder."));
        return;
    }
    FitDialog::accept();
}

} // namespace eMule
