#include "pch.h"
/// @file Ed3kHosterUploadDialog.cpp
/// @brief Shared Files › Upload to Hosters — implementation.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "dialogs/Ed3kHosterUploadDialog.h"

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "utils/AsyncMessageBox.h"
#include "utils/FileTypeIcons.h"
#include "utils/MenuUtils.h"
#include "utils/StatusBarNotifier.h"
#include "utils/StringUtils.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSet>
#include <QVBoxLayout>

namespace eMule {

namespace {

/// A hoster we can upload to: an account of ours, or one that takes uploads without login
bool usable(const QCborMap& h)
{
    return !h.value(QStringLiteral("account")).toString().isEmpty() || h.value(QStringLiteral("login")).toString() == u"none";
}

/// The name uploads go by: the account's domain, else the hoster's
QString hostName(const QCborMap& h)
{
    const QString account = h.value(QStringLiteral("account")).toString();
    return account.isEmpty() ? h.value(QStringLiteral("host")).toString() : account;
}

} // namespace

void Ed3kHosterUploadDialog::addMenu(QMenu* menu, IpcClient* ipc, QWidget* parent, const QStringList& md4s)
{
    auto* sub = menu->addMenu(menuIcon("Upload.ico"), tr("Upload to Hosters"));
    const bool canAsk = ipc && ipc->isConnected() && !md4s.isEmpty();
    sub->setEnabled(canAsk);
    auto* defaultAct = sub->addAction(tr("Default Hosters"));
    auto* chooseAct = sub->addAction(tr("Choose Hoster..."));
    sub->addSeparator();
    // automatic uploads: files marked here stay on the hosters (IPC SetHosterUploadKeep)
    auto* keepAct = sub->addAction(tr("Keep on Hosters"));
    keepAct->setCheckable(true);
    defaultAct->setEnabled(false);
    chooseAct->setEnabled(false);
    keepAct->setEnabled(false);
    connect(defaultAct, &QAction::triggered, parent, [ipc, parent, md4s] { start(ipc, parent, md4s, {}, -1); });
    connect(chooseAct, &QAction::triggered, parent, [ipc, parent, md4s] { choose(ipc, parent, md4s); });
    connect(keepAct, &QAction::triggered, parent, [ipc, parent, md4s](bool keep) { setKeep(ipc, parent, md4s, keep); });
    if (!canAsk)
        return;
    // the chosen hosters name the default entry; the menu is open meanwhile, so it fills in
    ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetHosterUploadHosts),
                     [defaultAct = QPointer<QAction>(defaultAct), chooseAct = QPointer<QAction>(chooseAct),
                      keepAct = QPointer<QAction>(keepAct), md4s](const Ipc::IpcMessage& resp) {
        if (!defaultAct || !chooseAct || !keepAct)
            return;
        const QCborMap data = resp.fieldMap(1);
        if (resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0)) {
            defaultAct->setText(data.value(QStringLiteral("error")).toString());
            return;
        }
        // checked only when every selected file carries the mark
        QSet<QString> kept;
        for (const QCborValue& v : data.value(QStringLiteral("keep")).toArray())
            kept.insert(v.toString().toLower());
        keepAct->setChecked(std::ranges::all_of(md4s, [&kept](const QString& m) { return kept.contains(m.toLower()); }));
        keepAct->setEnabled(true);
        QStringList chosen;
        bool any = false;
        for (const QCborValue& v : data.value(QStringLiteral("hosts")).toArray()) {
            const QCborMap h = v.toMap();
            any = any || usable(h);
            if (h.value(QStringLiteral("chosen")).toBool())
                chosen << hostName(h);
        }
        if (!data.value(QStringLiteral("ready")).toBool()) {
            defaultAct->setText(tr("Default Hosters (starting...)"));
            return;
        }
        if (!chosen.isEmpty()) {
            defaultAct->setText(tr("Default Hosters (%1)").arg(chosen.join(QStringLiteral(", "))));
            defaultAct->setEnabled(true);
        } else {
            defaultAct->setText(tr("Default Hosters (none chosen in the options)"));
        }
        chooseAct->setEnabled(any);
    });
}

Ed3kHosterUploadDialog::Ed3kHosterUploadDialog(const QCborArray& hosts, int fileCount, QWidget* parent)
    : FitDialog(parent)
{
    setWindowTitle(tr("Upload to Hosters"));
    auto* lay = new QVBoxLayout(this);
    lay->addWidget(new QLabel(tr("Upload %n file(s) to this hoster:", nullptr, fileCount), this));

    auto* form = new QFormLayout;
    m_hostCombo = new QComboBox(this);
    for (const QCborValue& v : hosts) {
        const QCborMap h = v.toMap();
        if (!usable(h))
            continue;
        const QString name = hostName(h);
        const QString kind = h.value(QStringLiteral("account")).toString().isEmpty() ? tr("no account needed") : tr("account");
        const QIcon icon = h.value(QStringLiteral("videoOnly")).toBool() ? fileTypeIcon(QStringLiteral("Video")) : QIcon();
        m_hostCombo->addItem(icon, QStringLiteral("%1 (%2)").arg(name, kind), name);
        m_hostCombo->setItemData(m_hostCombo->count() - 1, h.toVariantMap(), Qt::UserRole + 1);
    }
    m_hostCombo->model()->sort(0);
    form->addRow(tr("Hoster:"), m_hostCombo);

    auto* info = new QLabel(this);
    form->addRow(QString(), info);
    m_modeCombo = new QComboBox(this);
    m_modeCombo->addItem(tr("As in the options"), -1);
    m_modeCombo->addItem(tr("Plain zip (any unpacker)"), 0);
    m_modeCombo->addItem(tr("Sealed volumes (ed3k clients only)"), 1);
    form->addRow(tr("Format:"), m_modeCombo);
    const auto showInfo = [this, info] {
        const QCborMap h = QCborMap::fromVariantMap(m_hostCombo->currentData(Qt::UserRole + 1).toMap());
        updateHostInfo(info, h);
        // video hosts get the file itself
        m_modeCombo->setEnabled(!h.value(QStringLiteral("videoOnly")).toBool());
    };
    connect(m_hostCombo, &QComboBox::currentIndexChanged, this, showInfo);
    showInfo();
    lay->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("Upload"));
    buttons->button(QDialogButtonBox::Ok)->setEnabled(m_hostCombo->count() > 0);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    lay->addWidget(buttons);
}

QString Ed3kHosterUploadDialog::host() const
{
    return m_hostCombo->currentData().toString();
}

int Ed3kHosterUploadDialog::mode() const
{
    return m_modeCombo->currentData().toInt();
}

void Ed3kHosterUploadDialog::start(IpcClient* ipc, QWidget* parent, const QStringList& md4s, const QStringList& hosts, int mode)
{
    if (!ipc)
        return;
    QCborArray files;
    for (const QString& m : md4s)
        files.append(m);
    Ipc::IpcMessage msg(Ipc::IpcMsgType::StartHosterUpload);
    msg.append(files);
    msg.append(QCborArray::fromStringList(hosts));
    msg.append(qint64(mode));
    ipc->sendRequest(std::move(msg), [parent = QPointer<QWidget>(parent)](const Ipc::IpcMessage& resp) {
        if (resp.type() == Ipc::IpcMsgType::Result && resp.fieldBool(0)) {
            const qsizetype n = resp.fieldMap(1).value(QStringLiteral("ids")).toArray().size();
            StatusBarNotifier::post(tr("Hoster upload started for %n file(s).", nullptr, int(n)), 5000);
            return;
        }
        if (parent)
            AsyncMessageBox::warning(parent, tr("Upload to Hosters"), resp.fieldMap(1).value(QStringLiteral("error")).toString());
    });
}

void Ed3kHosterUploadDialog::setKeep(IpcClient* ipc, QWidget* parent, const QStringList& md4s, bool keep)
{
    if (!ipc)
        return;
    Ipc::IpcMessage msg(Ipc::IpcMsgType::SetHosterUploadKeep);
    msg.append(QCborArray::fromStringList(md4s));
    msg.append(keep);
    ipc->sendRequest(std::move(msg), [parent = QPointer<QWidget>(parent), keep, n = int(md4s.size())](const Ipc::IpcMessage& resp) {
        if (resp.type() == Ipc::IpcMsgType::Result && resp.fieldBool(0)) {
            StatusBarNotifier::post(keep ? tr("%n file(s) kept on the hosters.", nullptr, n)
                                         : tr("%n file(s) no longer kept on the hosters.", nullptr, n), 5000);
            return;
        }
        if (parent)
            AsyncMessageBox::warning(parent, tr("Keep on Hosters"), resp.fieldMap(1).value(QStringLiteral("error")).toString());
    });
}

void Ed3kHosterUploadDialog::choose(IpcClient* ipc, QWidget* parent, const QStringList& md4s)
{
    if (!ipc)
        return;
    ipc->sendRequest(Ipc::IpcMessage(Ipc::IpcMsgType::GetHosterUploadHosts),
                     [ipc = QPointer<IpcClient>(ipc), parent = QPointer<QWidget>(parent), md4s](const Ipc::IpcMessage& resp) {
        if (!ipc || !parent || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;
        auto* dlg = new Ed3kHosterUploadDialog(resp.fieldMap(1).value(QStringLiteral("hosts")).toArray(), int(md4s.size()), parent);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        connect(dlg, &QDialog::accepted, parent, [ipc, parent, md4s, dlg] {
            if (ipc && !dlg->host().isEmpty())
                start(ipc, parent, md4s, {dlg->host()}, dlg->mode());
        });
        dlg->show();
    });
}

void Ed3kHosterUploadDialog::updateHostInfo(QLabel* info, const QCborMap& h)
{
    const qint64 maxSize = h.value(QStringLiteral("maxSize")).toInteger();
    const QString login = h.value(QStringLiteral("login")).toString();
    QStringList parts;
    if (login == u"api")
        parts << tr("API upload");
    else if (login == u"web")
        parts << tr("web login");
    if (h.value(QStringLiteral("videoOnly")).toBool())
        parts << tr("video files only, sent as they are; links are not published");
    if (maxSize > 0)
        parts << tr("files up to %1").arg(formatByteSize(quint64(maxSize)));
    info->setText(parts.join(QStringLiteral(" · ")));
}

} // namespace eMule

#endif // EMULE_HAVE_HOSTER_UPLOAD
