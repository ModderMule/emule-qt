#include "pch.h"
/// @file TextFileEditDialog.cpp
/// @brief Plain text editor for config lists.

#include "dialogs/TextFileEditDialog.h"

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "utils/DialogSizing.h"
#include "utils/WebServices.h"
#include "utils/Log.h"

#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QShortcut>
#include <QTextDocument>
#include <QTimer>
#include <QCborMap>
#include <QCborValue>
#include <QVBoxLayout>

namespace eMule {

TextFileEditDialog::TextFileEditDialog(const QString& path, const QString& title, QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_path(path)
{
    build(title, QDir::toNativeSeparators(path));
    m_loaded = load();
    updateStatus();
}

bool TextFileEditDialog::edit(const QString& path, const QString& title, QWidget* parent)
{
    TextFileEditDialog dlg(path, title, parent);
    if (!dlg.isLoaded())
        return false;
    dlg.exec();
    return dlg.wasSaved();
}

void TextFileEditDialog::editConfig(IpcClient* ipc, const char* name, const QString& localPath,
                                    const QString& title, QWidget* parent, SavedFn onSaved)
{
    if (!ipc || !ipc->isConnected()) {
        if (localPath.isEmpty()) {
            QMessageBox::information(parent, title, tr("Not connected to a core."));
            return;
        }
        TextFileEditDialog dlg(localPath, title, parent);
        if (!dlg.isLoaded())
            return;
        dlg.exec();
        if (dlg.wasSaved() && onSaved)
            onSaved(dlg.m_savedText);
        return;
    }

    Ipc::IpcMessage req(Ipc::IpcMsgType::ReadConfigFile);
    req.append(QString::fromLatin1(name));
    ipc->sendRequest(std::move(req), [p = QPointer<QWidget>(parent), ipcPtr = QPointer<IpcClient>(ipc),
                                      fileName = QString::fromLatin1(name), title,
                                      onSaved = std::move(onSaved)](const Ipc::IpcMessage& resp) {
        if (!p || !ipcPtr || !resp.isValid())
            return;   // connection dropped
        // the dialog runs its own event loop: not inside the reply's dispatch
        QTimer::singleShot(0, p, [p, ipcPtr, fileName, title, onSaved, resp] {
            if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0)) {
                QMessageBox::warning(p, title, tr("The core could not read the file:\n%1").arg(resp.fieldString(1)));
                return;
            }
            if (!ipcPtr)
                return;
            const QCborMap m = resp.fieldMap(1);
            const QString text = QString::fromUtf8(qUncompress(m.value(QStringLiteral("text")).toByteArray()));
            // heap: the parent may go while it runs
            QPointer<TextFileEditDialog> dlg = new TextFileEditDialog(
                ipcPtr, fileName, m.value(QStringLiteral("path")).toString(), text, title, p);
            dlg->exec();
            if (!dlg)
                return;
            const bool saved = dlg->wasSaved();
            const QString last = dlg->m_savedText;
            delete dlg;
            if (saved && onSaved)
                onSaved(last);
        });
    });
}

void TextFileEditDialog::editWebServices(IpcClient* ipc, QWidget* parent)
{
    const bool core = ipc && ipc->isConnected();
    const QString local = core ? QString() : WebServices::editablePath();
    if (!core && local.isEmpty()) {
        QMessageBox::warning(parent, tr("Web Services"), tr("webservices.dat was not found in the config folder."));
        return;
    }
    editConfig(ipc, Ipc::ConfigFileName::WebServices, local, tr("Web Services"), parent, [core](const QString& text) {
        if (core)
            WebServices::instance().setCoreText(text);
    });
}

void TextFileEditDialog::done(int result)
{
    if (m_saving) {   // closes when the core answers
        m_closeAfterSave = true;
        m_closeResult = result;
        return;
    }
    if (m_edit->document()->isModified()) {
        const auto answer = QMessageBox::question(
            this, windowTitle(), tr("Save changes to %1?").arg(QFileInfo(m_path).fileName()),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
        if (answer == QMessageBox::Cancel)
            return;
        if (answer == QMessageBox::Save) {
            if (m_ipc) {
                m_closeAfterSave = true;
                m_closeResult = result;
            }
            if (!save())
                return;
        }
    }
    RememberedSizeDialog::done(result);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

TextFileEditDialog::TextFileEditDialog(IpcClient* ipc, const QString& name, const QString& path,
                                       const QString& text, const QString& title, QWidget* parent)
    : RememberedSizeDialog(parent)
    , m_path(path)
    , m_ipc(ipc)
    , m_name(name)
{
    build(title, ipc->isLocalConnection() ? QDir::toNativeSeparators(path)
                                          : tr("On the core: %1").arg(path));
    m_edit->setPlainText(text);
    m_edit->document()->setModified(false);
    m_loaded = true;
    updateStatus();
}

void TextFileEditDialog::build(const QString& title, const QString& shownPath)
{
    setWindowTitle(title);

    auto* layout = new QVBoxLayout(this);
    auto* pathLabel = new QLabel(shownPath, this);
    pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(pathLabel);

    m_edit = new QPlainTextEdit(this);
    m_edit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_edit->setLineWrapMode(QPlainTextEdit::NoWrap);
    layout->addWidget(m_edit, 1);

    auto* findRow = new QHBoxLayout;
    findRow->addWidget(new QLabel(tr("Find:"), this));
    m_findEdit = new QLineEdit(this);
    m_findEdit->setClearButtonEnabled(true);
    findRow->addWidget(m_findEdit, 1);
    auto* prevBtn = new QPushButton(tr("Previous"), this);
    auto* nextBtn = new QPushButton(tr("Next"), this);
    prevBtn->setAutoDefault(false);
    nextBtn->setAutoDefault(false);
    findRow->addWidget(prevBtn);
    findRow->addWidget(nextBtn);
    layout->addLayout(findRow);

    auto* bottomRow = new QHBoxLayout;
    m_status = new QLabel(this);
    bottomRow->addWidget(m_status, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Close, this);
    m_saveBtn = buttons->button(QDialogButtonBox::Save);
    m_saveBtn->setAutoDefault(false);
    buttons->button(QDialogButtonBox::Close)->setAutoDefault(false);
    bottomRow->addWidget(buttons);
    layout->addLayout(bottomRow);

    connect(m_saveBtn, &QPushButton::clicked, this, &TextFileEditDialog::save);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(nextBtn, &QPushButton::clicked, this, [this] { findNext(false); });
    connect(prevBtn, &QPushButton::clicked, this, [this] { findNext(true); });
    connect(m_findEdit, &QLineEdit::returnPressed, this, [this] { findNext(false); });
    connect(new QShortcut(QKeySequence::Find, this), &QShortcut::activated, this, [this] {
        m_findEdit->setFocus();
        m_findEdit->selectAll();
    });
    connect(new QShortcut(QKeySequence::FindNext, this), &QShortcut::activated, this, [this] { findNext(false); });
    connect(new QShortcut(QKeySequence::FindPrevious, this), &QShortcut::activated, this, [this] { findNext(true); });
    connect(new QShortcut(QKeySequence::Save, this), &QShortcut::activated, this, &TextFileEditDialog::save);
    connect(m_edit->document(), &QTextDocument::modificationChanged, this, &TextFileEditDialog::updateStatus);
    connect(m_edit, &QPlainTextEdit::blockCountChanged, this, &TextFileEditDialog::updateStatus);

    DialogSizing::applySize(this, {}, {720, 520}, DialogSizing::Fit::Layout);
}

bool TextFileEditDialog::load()
{
    QFile f(m_path);
    if (!f.exists())
        return true;
    if (!f.open(QIODevice::ReadOnly)) {
        logWarning(QStringLiteral("Cannot open %1: %2").arg(m_path, f.errorString()));
        QMessageBox::warning(this, windowTitle(),
                             tr("Cannot open %1:\n%2").arg(QDir::toNativeSeparators(m_path), f.errorString()));
        return false;
    }
    m_edit->setPlainText(QString::fromUtf8(f.readAll()));
    m_edit->document()->setModified(false);
    return true;
}

bool TextFileEditDialog::save()
{
    if (m_saving)
        return false;
    QString text = m_edit->toPlainText();
    if (!text.isEmpty() && !text.endsWith(u'\n'))
        text += u'\n';
    if (m_name.isEmpty())
        return saveLocal(text);

    if (!m_ipc || !m_ipc->isConnected()) {
        finishCoreSave(false, tr("Not connected to a core."));
        return false;
    }
    QByteArray packed = qCompress(text.toUtf8());
    if (packed.size() > qsizetype(Ipc::MaxPayloadSize) - 64 * 1024) {
        finishCoreSave(false, tr("The text is too large to send to the core."));
        return false;
    }
    m_saving = true;
    m_edit->setReadOnly(true);
    updateStatus();
    Ipc::IpcMessage req(Ipc::IpcMsgType::WriteConfigFile);
    req.append(m_name);
    req.append(QCborValue(packed));
    m_ipc->sendRequest(std::move(req), [self = QPointer<TextFileEditDialog>(this)](const Ipc::IpcMessage& resp) {
        if (!self)
            return;
        if (!resp.isValid())
            self->finishCoreSave(false, tr("The core did not answer."));
        else if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            self->finishCoreSave(false, resp.fieldString(1));
        else
            self->finishCoreSave(true, {});
    });
    return false;
}

void TextFileEditDialog::finishCoreSave(bool ok, const QString& error)
{
    m_saving = false;
    m_edit->setReadOnly(false);
    if (ok) {
        m_edit->document()->setModified(false);
        m_saved = true;
        m_savedText = m_edit->toPlainText();   // read-only since it was sent
    }
    updateStatus();
    const bool close = ok && m_closeAfterSave;
    m_closeAfterSave = false;
    // the box runs its own event loop: not inside the reply's dispatch
    QTimer::singleShot(0, this, [this, ok, close, error] {
        if (close)
            RememberedSizeDialog::done(m_closeResult);
        else if (!ok)
            QMessageBox::warning(this, windowTitle(), tr("Cannot save %1:\n%2").arg(m_path, error));
    });
}

bool TextFileEditDialog::saveLocal(QString text)
{
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly) || f.write(text.toUtf8()) < 0 || !f.commit()) {
        logWarning(QStringLiteral("Cannot save %1: %2").arg(m_path, f.errorString()));
        QMessageBox::warning(this, windowTitle(),
                             tr("Cannot save %1:\n%2").arg(QDir::toNativeSeparators(m_path), f.errorString()));
        return false;
    }
    m_edit->document()->setModified(false);
    m_saved = true;
    m_savedText = m_edit->toPlainText();
    return true;
}

void TextFileEditDialog::findNext(bool backward)
{
    const QString needle = m_findEdit->text();
    if (needle.isEmpty())
        return;
    const QTextDocument::FindFlags flags = backward ? QTextDocument::FindBackward : QTextDocument::FindFlags{};
    if (m_edit->find(needle, flags))
        return;
    // wrap around
    QTextCursor c = m_edit->textCursor();
    c.movePosition(backward ? QTextCursor::End : QTextCursor::Start);
    m_edit->setTextCursor(c);
    if (!m_edit->find(needle, flags))
        m_status->setText(tr("\"%1\" not found").arg(needle));
}

void TextFileEditDialog::updateStatus()
{
    const int lines = m_edit->document()->blockCount();
    QString text = tr("%n line(s)", nullptr, lines);
    if (m_saving)
        text += QStringLiteral(" · ") + tr("saving…");
    else if (m_edit->document()->isModified())
        text += QStringLiteral(" · ") + tr("modified");
    m_status->setText(text);
    m_saveBtn->setEnabled(m_loaded && !m_saving);
}

} // namespace eMule
