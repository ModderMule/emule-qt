#include "pch.h"
/// @file OpenLocalPath.cpp
/// @brief Opens a file or folder of this machine — see OpenLocalPath.h.

#include "utils/OpenLocalPath.h"

#include "utils/Log.h"

#include <QCoreApplication>
#include <QDir>
#include <QHash>
#include <QPointer>
#include <QTimer>

#include <chrono>
#include <memory>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include "utils/DiskPool.h"

#include <qt_windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <string>
#include <thread>

#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif
#else
#include <QProcess>
#endif

namespace eMule {

namespace {

/// xdg-open may run the program in the foreground, a shell dialog may wait for the user
constexpr auto kAnswerAfter = std::chrono::seconds(3);

struct Waiter {
    bool bound = false;   // has a context
    QPointer<const QObject> context;
    std::function<void(bool)> done;
};

struct Opening {
    QString path;
    std::vector<Waiter> waiters;
    bool answered = false;
};

using OpeningPtr = std::shared_ptr<Opening>;

/// Not answered yet, by path. Main thread only.
QHash<QString, OpeningPtr>& openings()
{
    static QHash<QString, OpeningPtr> s_openings;
    return s_openings;
}

void answer(const OpeningPtr& opening, bool opened)
{
    if (std::exchange(opening->answered, true))
        return;
    openings().remove(opening->path);
    for (const Waiter& w : std::exchange(opening->waiters, {}))
        if (w.done && (!w.bound || w.context))
            w.done(opened);
}

void failed(const OpeningPtr& opening, const QString& why)
{
    logWarning(QStringLiteral("Cannot open %1: ").arg(QDir::toNativeSeparators(opening->path)) + why);
    answer(opening, false);
}

#ifdef Q_OS_WIN

void start(const OpeningPtr& opening)
{
    // Not `cmd /c start`: cmd splits a name at & , ; = ^ %
    // Not the disk pool: a dialog left open would hold one of its threads
    std::thread([opening, native = QDir::toNativeSeparators(opening->path).toStdWString()] {
        const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        SHELLEXECUTEINFOW info{};
        info.cbSize = sizeof info;
        info.fMask = SEE_MASK_NOASYNC;   // this thread ends right after, and has no message loop
        info.lpFile = native.c_str();
        info.nShow = SW_SHOWNORMAL;
        const DWORD error = ::ShellExecuteExW(&info) ? ERROR_SUCCESS : ::GetLastError();
        if (SUCCEEDED(com))
            ::CoUninitialize();
        postToMainThread([opening, error] {
            if (error == ERROR_SUCCESS || error == ERROR_CANCELLED)   // the user said no
                answer(opening, true);
            else
                failed(opening, qt_error_string(int(error)));
        });
    }).detach();
}

#else

void start(const OpeningPtr& opening)
{
#ifdef Q_OS_MACOS
    const QString program = QStringLiteral("open");
#else
    const QString program = QStringLiteral("xdg-open");
#endif
    // No parent: a QProcess destroyed at quit kills a program xdg-open runs in the foreground
    auto* proc = new QProcess;
    proc->setStandardInputFile(QProcess::nullDevice());
    proc->setStandardOutputFile(QProcess::nullDevice());
#ifndef Q_OS_MACOS
    // that program's own output: neither collected here nor a broken pipe once we are gone
    proc->setStandardErrorFile(QProcess::nullDevice());
#endif
    QObject::connect(proc, &QProcess::errorOccurred, proc, [proc, opening, program](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;   // finished() follows
        proc->deleteLater();
        failed(opening, QStringLiteral("%1 could not be started (%2)").arg(program, proc->errorString()));
    });
    QObject::connect(proc, &QProcess::finished, proc, [proc, opening, program](int code, QProcess::ExitStatus status) {
        proc->deleteLater();
        if (status == QProcess::NormalExit && code == 0)
            return answer(opening, true);
        const QString detail = QString::fromLocal8Bit(proc->readAllStandardError()).trimmed();
        failed(opening, QStringLiteral("%1 exited with code ").arg(program) + QString::number(code)
                            + (detail.isEmpty() ? QString() : QStringLiteral(" - ") + detail));
    });
    proc->start(program, {opening->path});
}

#endif

} // namespace

void openLocalPath(const QString& path, const QObject* context, std::function<void(bool opened)> done)
{
    if (path.isEmpty()) {
        if (done)
            done(false);
        return;
    }
    Waiter waiter{context != nullptr, context, std::move(done)};
    if (const OpeningPtr running = openings().value(path)) {   // an impatient second click
        running->waiters.push_back(std::move(waiter));
        return;
    }
    const auto opening = std::make_shared<Opening>();
    opening->path = path;
    opening->waiters.push_back(std::move(waiter));
    openings().insert(path, opening);
    QTimer::singleShot(kAnswerAfter, qApp, [opening] { answer(opening, true); });
    start(opening);
}

} // namespace eMule
