#include "pch.h"
/// @file Ed3kFolderDetailDialog.cpp
/// @brief Details of an ed3k folder in Transfers — implementation.

#include "dialogs/Ed3kFolderDetailDialog.h"

#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "controls/Ed3kFolderFiles.h"
#include "utils/ArgStr.h"
#include "utils/DialogSizing.h"
#include "utils/IpcFeedback.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QDialogButtonBox>
#include <QDir>
#include <QFormLayout>
#include <QLabel>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

void Ed3kFolderDetailDialog::open(QWidget* parent, IpcClient* ipc, qint64 id)
{
    if (!ipc || !ipc->isConnected())
        return;
    ipc->requestEd3kSet(id, [parent = QPointer(parent), ipc = QPointer(ipc)](const Ipc::IpcMessage& reply) {
        if (!parent || !ipc || !IpcFeedback::checkOrWarn(reply, parent, tr("ed3k Folder")))
            return;
        auto* dlg = new Ed3kFolderDetailDialog(ipc, reply.fieldMap(1), parent);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->show();
    });
}

Ed3kFolderDetailDialog::Ed3kFolderDetailDialog(IpcClient* ipc, const QCborMap& set, QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_ipc(ipc)
    , m_id(set.value(QStringLiteral("id")).toInteger())
{
    setWindowIcon(skinIcon(QStringLiteral(":/icons/FolderOpen.ico")));

    auto* general = new QWidget;
    auto* form = new QFormLayout(general);
    m_name = addRow(form, tr("Name:"));
    m_count = addRow(form, tr("Files:"));
    m_done = addRow(form, tr("Completed:"));
    m_folder = addRow(form, tr("Folder:"));
    m_updates = addRow(form, tr("Updates:"));
    m_author = addRow(form, tr("Author key:"));
    m_link = addRow(form, tr("ed3k Link:"));
    m_error = addRow(form, tr("Problem:"));

    m_files = new Ed3kFolderFiles(true);
    auto* tabs = new QTabWidget(this);
    tabs->addTab(general, skinIcon(QStringLiteral(":/icons/FileInfo.ico")), tr("General"));
    tabs->addTab(m_files, skinIcon(QStringLiteral(":/icons/Folders.ico")), tr("Files"));
    tabs->setCurrentWidget(m_files);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    auto* box = new QVBoxLayout(this);
    box->addWidget(tabs, 1);
    box->addWidget(buttons);

    fill(set);
    DialogSizing::applySize(this, {}, QSize(620, 460), DialogSizing::Fit::Layout);

    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &Ed3kFolderDetailDialog::refresh);
    timer->start(3000);
}

void Ed3kFolderDetailDialog::fill(const QCborMap& set)
{
    const QString title = set.value(QStringLiteral("title")).toString();
    setWindowTitle(tr("ed3k Folder: %1").arg(title));
    const QCborArray members = set.value(QStringLiteral("members")).toArray();
    qint64 taken = 0, size = 0, done = 0;
    for (const auto& v : members) {
        const QCborMap m = v.toMap();
        if (m.value(QStringLiteral("skipped")).toBool())
            continue;
        const qint64 s = m.value(QStringLiteral("size")).toInteger();
        ++taken;
        size += s;
        done += std::min(s, m.value(QStringLiteral("done")).toInteger());
    }
    m_name->setText(title);
    m_count->setText(tr("%1 of %2, %3").arg(argStr(taken), argStr(members.size()), argStr(formatByteSize(size))));
    m_done->setText(QStringLiteral("%1 (%2%)").arg(formatByteSize(done)).arg(size > 0 ? 100.0 * double(done) / double(size) : 0.0, 0, 'f', 1));
    m_folder->setText(QDir::toNativeSeparators(set.value(QStringLiteral("dir")).toString()));
    const bool keep = set.value(QStringLiteral("policy")).toInteger() != 0;
    m_updates->setText(keep ? tr("Kept up to date") : tr("Fixed: this version only"));
    const auto optional = [](QLabel* label, const QString& text) {
        label->setText(text);
        if (auto* f = qobject_cast<QFormLayout*>(label->parentWidget()->layout()))
            f->setRowVisible(label, !text.isEmpty());
    };
    optional(m_author, set.value(QStringLiteral("author")).toString());
    optional(m_link, set.value(QStringLiteral("link")).toString());
    optional(m_error, set.value(QStringLiteral("error")).toString());
    if (members.isEmpty())
        m_files->showNote(tr("The list of files is being fetched…"));
    else
        m_files->setFiles(Ed3kFolderFiles::filesOf(members));
}

void Ed3kFolderDetailDialog::refresh()
{
    if (m_asking || !isVisible() || !m_ipc || !m_ipc->isConnected())
        return;
    m_asking = true;
    m_ipc->requestEd3kSet(m_id, [self = QPointer(this)](const Ipc::IpcMessage& reply) {
        if (!self)
            return;
        self->m_asking = false;
        if (reply.type() == Ipc::IpcMsgType::Result && reply.fieldBool(0))
            self->fill(reply.fieldMap(1));
    });
}

QLabel* Ed3kFolderDetailDialog::addRow(QFormLayout* form, const QString& label)
{
    auto* value = new QLabel;
    value->setTextFormat(Qt::PlainText);
    value->setTextInteractionFlags(Qt::TextSelectableByMouse);
    value->setWordWrap(true);
    form->addRow(label, value);
    return value;
}

} // namespace eMule
