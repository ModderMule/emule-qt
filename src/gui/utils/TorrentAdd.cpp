#include "pch.h"
/// @file TorrentAdd.cpp
/// @brief The one BitTorrent add exchange, shared by every GUI intake path.

#include "utils/TorrentAdd.h"

#include "app/IpcClient.h"
#include "utils/ScrollMessageBox.h"
#include "utils/StatusBarNotifier.h"

#include <QApplication>
#include <QCborArray>
#include <QCborMap>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>

#include <utility>

namespace eMule::gui {

namespace {

/// The optional fields from 3 on, positional: a null keeps one at the core's default when a later
/// one is given; trailing defaults are left out (older cores read the same request).
void appendOptional(Ipc::IpcMessage& msg, std::optional<bool> i2pOnly, std::optional<bool> stopAfterMetadata,
                    const QList<int>& wantedFiles, int category)
{
    QList<QCborValue> fields{i2pOnly ? QCborValue(*i2pOnly) : QCborValue(QCborValue::Null),
                             stopAfterMetadata ? QCborValue(*stopAfterMetadata) : QCborValue(QCborValue::Null),
                             QCborValue(QCborValue::Null), category > 0 ? QCborValue(category) : QCborValue(QCborValue::Null)};
    if (!wantedFiles.isEmpty()) {
        QCborArray wanted;
        for (const int f : wantedFiles)
            wanted.append(f);
        fields[2] = QCborValue(wanted);
    }
    while (!fields.isEmpty() && fields.last().isNull())
        fields.removeLast();
    for (const QCborValue& v : std::as_const(fields))
        msg.append(v);
}

} // namespace

QString btAddOutcomeText(BtAddOutcome outcome, const QString& title, const QString& detail)
{
    switch (outcome) {
    case BtAddOutcome::Added:
        return QObject::tr("Torrent \"%1\" added.").arg(title);
    case BtAddOutcome::Duplicate:
        return QObject::tr("\"%1\" is already in the torrent list.").arg(title);
    case BtAddOutcome::Invalid:
        return detail.isEmpty()
                   ? QObject::tr("\"%1\" is not a valid torrent or magnet link.").arg(title)
                   : QObject::tr("\"%1\" is not a valid torrent or magnet link.\n\n%2")
                         .arg(title, detail);
    case BtAddOutcome::NotRunning:
        return QObject::tr("BitTorrent is off — enable it in Options to add \"%1\".").arg(title);
    case BtAddOutcome::Failed:
        break;
    }
    return detail.isEmpty() ? QObject::tr("Could not add \"%1\".").arg(title)
                            : QObject::tr("Could not add \"%1\".\n\n%2").arg(title, detail);
}

BtAddReply decodeTorrentAddReply(const Ipc::IpcMessage& resp)
{
    BtAddReply out;
    if (!resp.isValid()) {
        out.dropped = true;
        return out;
    }
    if (resp.type() == Ipc::IpcMsgType::Error) {
        // 503: the engine is not built or not running
        out.outcome = resp.fieldInt(0) == 503 ? BtAddOutcome::NotRunning : BtAddOutcome::Failed;
        out.detail = resp.fieldString(1);
        return out;
    }
    if (!resp.fieldBool(0))
        return out;
    const QCborMap result = resp.fieldMap(1);
    const auto raw = result.value(QStringLiteral("outcome")).toInteger(int(BtAddOutcome::Failed));
    out.outcome = raw >= 0 && raw <= int(BtAddOutcome::Failed) ? static_cast<BtAddOutcome>(raw)
                                                               : BtAddOutcome::Failed;
    out.id = result.value(QStringLiteral("id")).toString();
    out.detail = result.value(QStringLiteral("message")).toString();
    return out;
}

Ipc::IpcMessage torrentFileRequest(const QByteArray& data, const QString& savePath, bool paused,
                                   std::optional<bool> i2pOnly, std::optional<bool> stopAfterMetadata,
                                   const QList<int>& wantedFiles, int category)
{
    Ipc::IpcMessage msg(Ipc::IpcMsgType::AddTorrentFile);
    msg.append(QCborValue(data));
    msg.append(savePath);
    msg.append(paused);
    appendOptional(msg, i2pOnly, stopAfterMetadata, wantedFiles, category);
    return msg;
}

Ipc::IpcMessage magnetRequest(const QString& uri, const QString& savePath, bool paused,
                              std::optional<bool> i2pOnly, std::optional<bool> stopAfterMetadata, int category)
{
    Ipc::IpcMessage msg(Ipc::IpcMsgType::AddMagnet);
    msg.append(uri);
    msg.append(savePath);
    msg.append(paused);
    // field 5 is unused for a magnet: null
    appendOptional(msg, i2pOnly, stopAfterMetadata, {}, category);
    return msg;
}

void sendTorrentAdd(IpcClient* ipc, QWidget* parent, const QString& title,
                    Ipc::IpcMessage request, std::function<void(bool added)> done)
{
    if (!ipc || !ipc->isConnected()) {
        if (done)
            done(false);
        return;
    }

    const QPointer<QWidget> safeParent(parent);
    ipc->sendRequest(std::move(request),
        [safeParent, title, done = std::move(done)](const Ipc::IpcMessage& resp) {
        const BtAddReply reply = decodeTorrentAddReply(resp);
        if (reply.dropped) {
            if (done)
                done(false);
            return;
        }
        const BtAddOutcome outcome = reply.outcome;
        const QString text = btAddOutcomeText(outcome, title, reply.detail);
        if (outcome == BtAddOutcome::Added || outcome == BtAddOutcome::Duplicate) {
            StatusBarNotifier::post(text, 5000);
            if (done)
                done(outcome == BtAddOutcome::Added);
            return;
        }

        QTimer::singleShot(0, qApp, [safeParent, text] {
            QMessageBox::warning(safeParent, QObject::tr("Add Torrent"), text);
        });
        if (done)
            done(false);
    });
}

void confirmKnownTorrents(IpcClient* ipc, QWidget* parent, const QString& boxTitle,
                          const QList<KnownTorrentItem>& items,
                          std::function<void(const QList<qsizetype>& keep)> done)
{
    QList<qsizetype> all;
    for (qsizetype i = 0; i < items.size(); ++i)
        all << i;
    if (!ipc || !ipc->isConnected() || items.isEmpty()) {
        done(all);
        return;
    }
    QCborArray query;
    for (const KnownTorrentItem& item : items)
        query.append(item.magnet.isEmpty() ? QCborValue(item.data) : QCborValue(item.magnet));
    Ipc::IpcMessage msg(Ipc::IpcMsgType::GetTorrentKnownTypes);
    msg.append(QCborValue(query));

    const QPointer<QWidget> safeParent(parent);
    const bool hadParent = parent != nullptr;
    QStringList titles;
    for (const KnownTorrentItem& item : items)
        titles << item.title;
    ipc->sendRequest(std::move(msg), [=, done = std::move(done)](const Ipc::IpcMessage& resp) {
        // no answer (older core, lost connection): added as before
        const QCborArray types = resp.fieldBool(0) ? resp.fieldArray(1) : QCborArray{};
        // off the reply's stack before anything modal opens (NzbAdd.h)
        QTimer::singleShot(0, qApp, [=] {
            if (hadParent && !safeParent)
                return;
            QList<qsizetype> fresh;
            QStringList lines;
            for (qsizetype i = 0; i < titles.size(); ++i) {
                const qint64 t = i < types.size() ? types.at(i).toInteger() : 0;
                if (t != 3 && t != 4) {   // KnownType Downloaded / Cancelled
                    fresh << i;
                    continue;
                }
                lines << (t == 3 ? QObject::tr("%1 (downloaded before)") : QObject::tr("%1 (cancelled before)"))
                             .arg(titles.at(i));
            }
            if (lines.isEmpty()) {
                done(all);
                return;
            }
            const auto answer = ScrollMessageBox::question(
                safeParent, boxTitle,
                QObject::tr("You have already downloaded or cancelled the following torrent(s). "
                            "Download them again?\n\n%1").arg(lines.join(QLatin1Char('\n'))),
                QMessageBox::Yes | QMessageBox::No);
            if (hadParent && !safeParent)
                return;
            done(answer == QMessageBox::Yes ? all : fresh);
        });
    });
}

} // namespace eMule::gui
