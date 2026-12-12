/// @file Ed3kHosterUploadBridge.cpp
/// @brief Hoster uploads over IPC — implementation.

#include "Ed3kHosterUploadBridge.h"

#include "IpcServer.h"

#include <QCborArray>
#include <QCoreApplication>
#include <QJsonArray>
#include <QPointer>
#include <QTimer>

#ifdef EMULE_HAVE_HOSTER_UPLOAD
#include "Ed3kHosterUpload.h"
#endif

namespace eMule::Ed3kHosterUploadBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

#ifdef EMULE_HAVE_HOSTER_UPLOAD
QPointer<ed3k::Ed3kHosterUpload> s_upload;
#endif

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

QString tr(const char* text)
{
    return QCoreApplication::translate("eMule::Ed3kHosterUploadBridge", text);
}

#ifdef EMULE_HAVE_HOSTER_UPLOAD
QList<QByteArray> md4List(const QCborArray& a)
{
    QList<QByteArray> out;
    for (const QCborValue& v : a)
        if (const QByteArray m = QByteArray::fromHex(v.toString().toLatin1()); m.size() == 16)
            out.append(m);
    return out;
}

void answer(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    ed3k::Ed3kHosterUpload& up = *s_upload;
    switch (msg.type()) {
    case IpcMsgType::GetHosterUploads:
        reply(IpcMessage::makeResult(seq, true, uploadsToCbor()));
        return;
    case IpcMsgType::GetHosterUploadHosts:
        reply(IpcMessage::makeResult(seq, true, QCborMap::fromJsonObject(up.hostsJson())));
        return;
    case IpcMsgType::StartHosterUpload: {
        QStringList hosts;
        for (const QCborValue& h : msg.fieldArray(1))
            hosts.append(h.toString());
        const qint64 mode = msg.fieldInt(2);
        const auto ids = up.startUploads(md4List(msg.fieldArray(0)), hosts, mode == 0 || mode == 1 ? std::optional<int>(int(mode)) : std::nullopt);
        if (!ids) {
            reply(failure(seq, ids.error()));
            return;
        }
        QCborArray a;
        for (const QString& id : *ids)
            a.append(id);
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("ids"), a}}));
        return;
    }
    case IpcMsgType::HosterUploadAction:
        if (up.action(msg.fieldString(0), msg.fieldString(1)))
            reply(IpcMessage::makeResult(seq, true));
        else
            reply(failure(seq, tr("No such upload or action.")));
        return;
    case IpcMsgType::SetHosterUploadKeep:
        up.setKeep(md4List(msg.fieldArray(0)), msg.fieldBool(1));
        reply(IpcMessage::makeResult(seq, true));
        return;
    default:
        reply(failure(seq, tr("Unknown request.")));
    }
}
#endif

} // namespace

void setUpload(ed3k::Ed3kHosterUpload* upload)
{
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    s_upload = upload;
#else
    (void)upload;
#endif
}

bool isUploadRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    return t >= static_cast<int>(IpcMsgType::GetHosterUploads) && t <= static_cast<int>(IpcMsgType::GetHosterUploadHosts);
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isUploadRequest(msg.type()))
        return false;
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    if (s_upload) {
        answer(msg, reply);
        return true;
    }
    reply(failure(msg.seqId(), tr("Hoster uploads are not running (ed3k is off).")));
#else
    reply(failure(msg.seqId(), tr("This build has no hoster uploads.")));
#endif
    return true;
}

QCborMap uploadsToCbor()
{
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    if (s_upload)
        return QCborMap::fromJsonObject(s_upload->jobsJson());
#endif
    return QCborMap{{QStringLiteral("enabled"), false}, {QStringLiteral("jobs"), QCborArray{}}};
}

void pushChanged(IpcServer& server)
{
    // coalesced: progress and state changes come in bursts
    static bool pending = false;
    if (pending)
        return;
    pending = true;
    QTimer::singleShot(500, &server, [srv = QPointer<IpcServer>(&server)] {
        pending = false;
        if (!srv || !srv->hasSubscriber(IpcMsgType::PushHosterUploads))
            return;   // Hoster refetches when it shows
        IpcMessage msg(IpcMsgType::PushHosterUploads, 0);
        msg.append(uploadsToCbor());
        srv->broadcast(msg);
    });
}

} // namespace eMule::Ed3kHosterUploadBridge
