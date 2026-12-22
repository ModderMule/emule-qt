#include "pch.h"
/// @file CreditDownloadMenu.cpp
/// @brief Highspeed download of single files — implementation.

#include "utils/CreditDownloadMenu.h"

#include "utils/AsyncMessageBox.h"

#ifdef EMULE_CREDIT_DOWNLOAD_MENU

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "prefs/Preferences.h"
#include "utils/CreditsText.h"
#include "utils/MenuUtils.h"

#include <QAction>
#include <QActionGroup>
#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>

#include <array>

namespace eMule::CreditDownloadMenu {

namespace {

/// the translation context (lupdate reads Q_DECLARE_TR_FUNCTIONS)
struct Words {
    Q_DECLARE_TR_FUNCTIONS(CreditDownloadMenu)
};

enum Mode { Off = 0, On = 1, Manual = 2 };

QString factorText(int tenths)
{
    return QLocale().toString(tenths / 10.0, 'f', 1);
}

QString errorText(qint64 error, qint64 needed)
{
    QString text;
    switch (error) {
    case 2:
        text = Words::tr("The credit account is overdrawn: nothing is bid.");
        break;
    case 3:
        text = Words::tr("You do not have enough credits. This highspeed download needs at least %1 credits.")
                   .arg(creditsNumber(needed));
        break;
    case 4:
        text = Words::tr("Highspeed download cannot be disabled for single files while its autostart is running.");
        break;
    default:
        text = Words::tr("Credits are not in use.");
        break;
    }
    return text;
}

void showError(QWidget* parent, const QCborMap& m)
{
    AsyncMessageBox::information(parent, Words::tr("Highspeed Download"),
                                 errorText(m.value(QStringLiteral("error")).toInteger(0), m.value(QStringLiteral("needed")).toInteger()));
}

void send(QWidget* parent, IpcClient* ipc, const QStringList& hashes, Mode mode, int factor)
{
    if (!ipc || !ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::SetEd3kCreditFiles);
    req.append(QCborArray::fromStringList(hashes));
    req.append(qint64(mode));
    req.append(qint64(factor));
    ipc->sendRequest(std::move(req), [parent = QPointer(parent)](const Ipc::IpcMessage& resp) {
        if (parent && resp.type() == Ipc::IpcMsgType::Result && !resp.fieldBool(0))
            showError(parent, resp.fieldMap(1));
    });
}

} // namespace

QString menuText()
{
    return Words::tr("Highspeed Download (Credits)");
}

void add(QMenu* menu, QWidget* parent, IpcClient* ipc, const QStringList& hashes, bool ed3k)
{
    if (!thePrefs.ed3kEnabled())
        return;
    QPointer<QMenu> sub = menu->addMenu(menuIcon("Ed3k.ico"), menuText());
    sub->setToolTipsVisible(true);   // why an entry is grey
    auto* group = new QActionGroup(sub);
    std::array<QPointer<QAction>, 3> acts;
    const std::array texts{Words::tr("Disable"), Words::tr("Enable"), Words::tr("Enable (manual)...")};
    for (std::size_t i = 0; i < acts.size(); ++i) {
        acts[i] = sub->addAction(texts[i]);
        acts[i]->setCheckable(true);
        acts[i]->setEnabled(false);
        group->addAction(acts[i]);
    }
    sub->menuAction()->setEnabled(ed3k);
    if (hashes.isEmpty() || !ipc || !ipc->isConnected())
        return;
    Ipc::IpcMessage req(Ipc::IpcMsgType::GetEd3kCreditFiles);
    req.append(QCborArray::fromStringList(hashes.mid(0, Ipc::MaxEd2kLinkBatch)));
    ipc->sendRequest(std::move(req), [sub, acts, parent = QPointer(parent), ipc = QPointer(ipc)](const Ipc::IpcMessage& resp) {
        if (!sub || !parent || resp.type() != Ipc::IpcMsgType::Result || !resp.fieldBool(0))
            return;
        const QCborMap m = resp.fieldMap(1);
        QStringList known;
        int mode = -1;   // of all, -2: they differ
        int own = 0;
        for (const auto& v : m.value(QStringLiteral("files")).toArray()) {
            const QCborMap f = v.toMap();
            known << f.value(QStringLiteral("h")).toString();
            const int fm = int(f.value(QStringLiteral("mode")).toInteger(0));
            mode = mode == -1 || mode == fm ? fm : -2;
            if (own == 0)
                own = int(f.value(QStringLiteral("factor")).toInteger(0));
        }
        if (known.isEmpty())
            return;
        sub->menuAction()->setEnabled(true);
        const int factor = int(m.value(QStringLiteral("factor")).toInteger(50));
        if (acts[On])
            acts[On]->setText(Words::tr("Enable (%1)").arg(factorText(factor)));
        if (acts[Manual] && mode == Manual)
            acts[Manual]->setText(Words::tr("Enable (manual, %1)...").arg(factorText(own)));
        if (mode >= Off && acts[std::size_t(mode)])
            acts[std::size_t(mode)]->setChecked(true);
        const auto allow = [&acts](Mode which, qint64 error, qint64 needed) {
            if (QAction* act = acts[std::size_t(which)]) {
                act->setEnabled(error == 0);
                act->setToolTip(error == 0 ? act->text() : errorText(error, needed));
            }
        };
        const auto num = [&m](QLatin1StringView key) { return m.value(key).toInteger(0); };
        allow(Off, m.value(QStringLiteral("autoActive")).toBool() ? 4 : 0, 0);
        allow(On, num(QLatin1StringView("onError")), num(QLatin1StringView("onNeeded")));
        allow(Manual, num(QLatin1StringView("manualError")), num(QLatin1StringView("manualNeeded")));
        for (const int i : {Off, On})
            if (acts[std::size_t(i)])
                QObject::connect(acts[std::size_t(i)], &QAction::triggered, parent, [parent, ipc, known, i] { send(parent, ipc, known, Mode(i), 0); });
        if (acts[Manual])
            QObject::connect(acts[Manual], &QAction::triggered, parent, [parent, ipc, known, start = own > 0 ? own : factor] {
                bool ok = false;
                const double v = QInputDialog::getDouble(parent, Words::tr("Highspeed Download"), Words::tr("Credits per MiB paid at most:"),
                                                         start / 10.0, Ed3kCreditPrefs::kAutoFactorMin / 10.0,
                                                         Ed3kCreditPrefs::kAutoFactorMax / 10.0, 1, &ok, {}, 0.5);
                if (ok)
                    send(parent, ipc, known, Manual, int(Ed3kCreditPrefs::autoFactorOf(v)));
            });
    });
}

} // namespace eMule::CreditDownloadMenu

#endif // EMULE_CREDIT_DOWNLOAD_MENU
