#pragma once

/// @file Ed3kKeyMove.h
/// @brief "Move to ... ed3k Key" of many files (hops.md §1): one MoveEd3kFileKey per file,
/// one answer for the lot.

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QCborMap>
#include <QPointer>
#include <QStringList>

#include <functional>
#include <memory>

namespace eMule {

/// Sends MoveEd3kFileKey for each of @p ids (roots or MD4s); @p done runs once, after the
/// last reply, with how many moved and the first refusal. Was: a list refresh per reply,
/// a whole share moved = thousands of full Shared Files fetches, GUI RAM ran out (report 99).
/// Not run once @p context is gone.
inline void sendEd3kKeyMoves(IpcClient* ipc, QObject* context, const QStringList& ids, bool toAnon,
                             std::function<void(int moved, int failed, const QString& firstError)> done)
{
    if (!ipc || ids.isEmpty())
        return;
    struct Batch {
        QPointer<QObject> context;
        std::function<void(int, int, const QString&)> done;
        qsizetype pending = 0;
        int moved = 0;
        int failed = 0;
        QString firstError;
    };
    auto batch = std::make_shared<Batch>();
    batch->context = context;
    batch->done = std::move(done);
    batch->pending = ids.size();
    for (const QString& id : ids) {
        Ipc::IpcMessage msg(Ipc::IpcMsgType::MoveEd3kFileKey);
        msg.append(id);   // a root, or the MD4 of a shared file (IpcProtocol.h)
        msg.append(toAnon);
        ipc->sendRequest(std::move(msg), [batch](const Ipc::IpcMessage& r) {
            if (r.type() == Ipc::IpcMsgType::Result && r.fieldBool(0)) {
                ++batch->moved;
            } else {
                ++batch->failed;
                if (batch->firstError.isEmpty())
                    batch->firstError = r.type() == Ipc::IpcMsgType::Result
                        ? r.fieldMap(1).value(QStringLiteral("error")).toString()
                        : r.fieldString(1);
            }
            if (--batch->pending == 0 && batch->context)
                batch->done(batch->moved, batch->failed, batch->firstError);
        });
    }
}

} // namespace eMule
