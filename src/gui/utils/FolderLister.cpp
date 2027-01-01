#include "pch.h"
/// @file FolderLister.cpp
/// @brief The core's folders, local or over IPC — implementation.

#include "utils/FolderLister.h"

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "prefs/Preferences.h"
#include "utils/DiskWaitWatch.h"
#include "utils/SharedDirState.h"

#include <QCborArray>
#include <QCoreApplication>
#include <QDir>
#include <QInputDialog>
#include <QMessageBox>
#include <QPointer>
#include <QThreadPool>

namespace eMule::FolderLister {

namespace {

/// Disk reads for a local core. Never deleted: a listing stuck on an offline
/// share must not hold up quitting (QThreadPool's dtor waits).
QThreadPool& diskPool()
{
    static QThreadPool* pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(4);
        return p;
    }();
    return *pool;
}

/// Runs @p work on the disk pool, hands its result to @p deliver on the GUI thread
/// while @p ctx lives. An offline UNC share blocks for seconds (SMB timeout).
template <typename Work, typename Deliver>
void runOffThread(QObject* ctx, Work work, Deliver deliver)
{
    diskPool().start([guard = QPointer<QObject>(ctx), watch = DiskWaitWatch::begin(ctx), work, deliver] {
        auto result = work();
        auto* app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(app, [guard, watch, deliver, result] {
            DiskWaitWatch::end(watch);
            if (guard)
                deliver(result);
        }, Qt::QueuedConnection);
    });
}

/// Sends @p msg; @p answer gets the reply, or an invalid message when none can come
/// (not connected). The ctx's DiskWaitWatch counts it meanwhile.
void askCore(IpcClient* ipc, Ipc::IpcMessage msg, QObject* ctx, std::function<void(const Ipc::IpcMessage&)> answer)
{
    const QPointer<DiskWaitWatch> watch = DiskWaitWatch::begin(ctx);
    const int seq = ipc->sendRequest(std::move(msg), [guard = QPointer<QObject>(ctx), watch, answer](const Ipc::IpcMessage& resp) {
        DiskWaitWatch::end(watch);
        if (guard)
            answer(resp);
    });
    if (seq < 0) {
        DiskWaitWatch::end(watch);
        // later, as promised: callers may be mid-setup
        QMetaObject::invokeMethod(ctx, [answer] { answer(Ipc::IpcMessage{}); }, Qt::QueuedConnection);
    }
}

/// The core answers for its disk; without one (offline Options) this host's is read
bool viaCore(const IpcClient* ipc)
{
    return remote(ipc) || (ipc && ipc->isConnected());
}

/// Asks CheckFolders; @p read takes each row. One state per path or not ok.
template <typename T>
void checkFolders(IpcClient* ipc, const QStringList& paths, bool details, QObject* ctx,
                  std::function<T(const QCborValue&)> read, std::function<void(bool, const QList<T>&)> done)
{
    Ipc::IpcMessage msg(Ipc::IpcMsgType::CheckFolders);
    msg.append(QCborArray::fromStringList(paths));
    msg.append(details);
    askCore(ipc, std::move(msg), ctx, [n = paths.size(), read, done](const Ipc::IpcMessage& resp) {
        QList<T> states;
        const QCborArray arr = resp.isValid() && resp.fieldBool(0) ? resp.fieldArray(1) : QCborArray{};
        const bool ok = arr.size() == n;
        if (ok)
            for (const QCborValue& v : arr)
                states.append(read(v));
        done(ok, states);
    });
}

struct ListResult {
    bool ok = false;
    QList<FolderEntry> rows;
    QString home;
};

} // namespace

bool remote(const IpcClient* ipc)
{
    return ipc && !ipc->isLocalConnection();
}

void list(IpcClient* ipc, const QString& path, QObject* ctx, Rows done)
{
    if (!remote(ipc)) {
        runOffThread(
            ctx,
            [path] {
                return ListResult{path.isEmpty() || QFileInfo(path).isDir(),
                                  path.isEmpty() ? folderRoots() : subfolders(path), QDir::homePath()};
            },
            [done = std::move(done)](const ListResult& r) { done(r.ok, r.rows, r.home); });
        return;
    }
    Ipc::IpcMessage msg(Ipc::IpcMsgType::ListFolders);
    msg.append(path);
    msg.append(false);
    askCore(ipc, std::move(msg), ctx, [done = std::move(done)](const Ipc::IpcMessage& resp) {
        QList<FolderEntry> rows;
        const bool ok = resp.isValid() && resp.fieldBool(0);
        if (ok) {
            for (const QCborValue& v : resp.fieldArray(1)) {
                const QCborArray r = v.toArray();
                rows.append({r.at(0).toString(), r.at(1).toString(), r.at(2).toBool(), r.at(3).toString()});
            }
        }
        done(ok, rows, ok ? resp.fieldString(2) : QString());
    });
}

void tree(IpcClient* ipc, const QString& root, QObject* ctx, std::function<void(const QStringList&)> done)
{
    if (!remote(ipc)) {
        runOffThread(ctx, [root] { return folderTree(root); },
                     [done = std::move(done)](const QStringList& paths) { done(paths); });
        return;
    }
    Ipc::IpcMessage msg(Ipc::IpcMsgType::ListFolders);
    msg.append(root);
    msg.append(true);
    askCore(ipc, std::move(msg), ctx, [done = std::move(done)](const Ipc::IpcMessage& resp) {
        QStringList paths;
        if (resp.isValid() && resp.fieldBool(0))
            for (const QCborValue& v : resp.fieldArray(1))
                paths.append(v.toArray().at(1).toString());
        done(paths);
    });
}

void pathStates(IpcClient* ipc, const QStringList& paths, QObject* ctx, States done)
{
    if (!viaCore(ipc)) {
        runOffThread(
            ctx,
            [paths] {
                QList<PathState> states;
                states.reserve(paths.size());
                for (const QString& p : paths)
                    states.append(pathState(p));
                return states;
            },
            [done = std::move(done)](const QList<PathState>& states) { done(true, states); });
        return;
    }
    checkFolders<PathState>(ipc, paths, false, ctx,
                            [](const QCborValue& v) { return static_cast<PathState>(v.toInteger()); }, std::move(done));
}

void folderStatus(IpcClient* ipc, const QStringList& paths, QObject* ctx,
                  std::function<void(bool, const QList<FolderStatus>&)> done)
{
    if (!viaCore(ipc)) {
        runOffThread(
            ctx,
            [paths] {
                QList<FolderStatus> states;
                for (const QString& p : paths)
                    states.append(eMule::folderStatus(p));
                return states;
            },
            [done = std::move(done)](const QList<FolderStatus>& states) { done(true, states); });
        return;
    }
    checkFolders<FolderStatus>(ipc, paths, true, ctx, [](const QCborValue& v) {
        const QCborArray r = v.toArray();
        FolderStatus s{static_cast<PathState>(r.at(0).toInteger()), r.at(1).toBool(), r.at(2).toBool(), {}};
        if (const qint64 free = r.at(3).toInteger(-1); free >= 0)
            s.free = free;
        return s;
    }, std::move(done));
}

void shareScan(IpcClient* ipc, const QStringList& dirs, QObject* ctx,
               std::function<void(bool, const ShareScan&)> done)
{
    if (!viaCore(ipc)) {
        runOffThread(
            ctx,
            [dirs, skipped = thePrefs.skippedShareExtensions(), configDir = thePrefs.configDir()] {
                return scanShareFolders(dirs, skipped, configDir);
            },
            [done = std::move(done)](const ShareScan& scan) { done(true, scan); });
        return;
    }
    Ipc::IpcMessage msg(Ipc::IpcMsgType::ScanShareFolders);
    msg.append(QCborArray::fromStringList(dirs));
    askCore(ipc, std::move(msg), ctx, [done = std::move(done)](const Ipc::IpcMessage& resp) {
        ShareScan scan;
        const bool ok = resp.isValid() && resp.fieldBool(0);
        if (ok) {
            scan.files = static_cast<int>(resp.fieldInt(1));
            scan.sensitive = static_cast<int>(resp.fieldInt(2));
            for (const QCborValue& v : resp.fieldArray(3))
                scan.listed << v.toString();
            scan.cut = resp.fieldBool(4);
        }
        done(ok, scan);
    });
}

void makeLocalFolders(const QStringList& paths, QObject* ctx, std::function<void(const QString& failed)> done)
{
    runOffThread(
        ctx,
        [paths] {
            for (const QString& p : paths)
                if (!QDir().mkpath(p))
                    return p;
            return QString();
        },
        [done = std::move(done)](const QString& failed) { done(failed); });
}

QString askUncShare(QWidget* parent)
{
    bool ok = false;
    const QString typed = QInputDialog::getText(
        parent, QCoreApplication::translate("eMule::FolderLister", "Add UNC Share"),
        QCoreApplication::translate("eMule::FolderLister", "Network folder (\\\\server\\share):"),
        QLineEdit::Normal, QStringLiteral("\\\\"), &ok).trimmed();
    if (!ok || typed.isEmpty() || typed == QLatin1String("\\\\"))
        return {};
    if (uncShareRoot(typed).isEmpty()) {
        QMessageBox::warning(parent, QCoreApplication::translate("eMule::FolderLister", "Invalid Path"),
                             QCoreApplication::translate("eMule::FolderLister",
                                 "Not a UNC path. Enter it like \\\\server\\share or \\\\server\\share\\folder."));
        return {};
    }
    // a GUI on macOS adds shares for a core on Windows: '\\' by hand, "//" kept
    return SharedDirState::cleanDir(typed);
}

} // namespace eMule::FolderLister
