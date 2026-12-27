#include "pch.h"
/// @file SingleInstance.cpp
/// @brief One GUI per user (default profile) or per install dir and --config profile.

#include "app/SingleInstance.h"

#include "utils/FileAssociation.h"
#include "utils/Log.h"

#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMetaMethod>
#include <QThread>

#include <algorithm>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace eMule {

namespace {

constexpr char kAck = 1;
constexpr int kTakeOverMs = 2000;
constexpr int kRetryMs = 100;

QString lockPath(const QString& name)
{
    return QDir::tempPath() + QLatin1Char('/') + name + QStringLiteral(".lock");
}

/// Same dir however it was spelled: symlinks, trailing slash, case on Windows.
QString canonicalDir(const QString& dir)
{
    const QFileInfo info(dir);
    QString path = info.canonicalFilePath();
    if (path.isEmpty())
        path = QDir::cleanPath(info.absoluteFilePath());
#ifdef Q_OS_WIN
    path = path.toLower();
#endif
    return path;
}

QString makeServerName(const QString& appDir, const QString& configDir)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    // Per user: a Windows pipe name is machine-wide, and a terminal server runs
    // a session per user
    hash.addData(canonicalDir(QDir::homePath()).toUtf8());
    hash.addData(QByteArrayView("\n"));
    // Both empty: the user's default instance, the same for every install
    if (appDir.isEmpty() && configDir.isEmpty()) {
        hash.addData(QByteArrayView("default"));
    } else {
        hash.addData(canonicalDir(appDir).toUtf8());
        hash.addData(QByteArrayView("\n"));
        hash.addData(canonicalDir(configDir).toUtf8());
    }
    // Short: a Unix socket path is limited to ~104 bytes and lives in the temp dir
    return QStringLiteral("emuleqt-gui-")
           + QString::fromLatin1(hash.result().toHex().left(16));
}

} // namespace

SingleInstance::SingleInstance(const QString& appDir, const QString& configDir, QObject* parent)
    : QObject(parent)
    , m_serverName(makeServerName(appDir, configDir))
    , m_scriptName(m_serverName + QStringLiteral("-s"))
    , m_lock(lockPath(m_serverName))
    , m_scriptLock(lockPath(m_scriptName))
{
    // Never stale while the owner lives; QLockFile checks the pid of a dead one
    m_lock.setStaleLockTime(0);
    m_scriptLock.setStaleLockTime(0);

    m_takeOver.setInterval(kTakeOverMs);
    connect(&m_takeOver, &QTimer::timeout, this, [this] {
        if (m_scriptWindow ? tryBecomeScriptWindow() : tryBecomePrimary())
            m_takeOver.stop();
    });
}

SingleInstance::~SingleInstance()
{
    if (m_server)
        m_server->close();
}

SingleInstance::Start SingleInstance::start(const QStringList& args, bool ownWindow, int timeoutMs)
{
    const bool links = hasLinks(args);
    QElapsedTimer timer;
    timer.start();
    do {
        if (m_lock.tryLock(0)) {
            // No normal window: a connect script's one takes the links. Not listening yet,
            // so other link starts wait here instead of handing theirs to us.
            if (links && sendTo(m_scriptName, args, timeoutMs / 2) == Sent::Taken) {
                m_lock.unlock();
                return Start::HandedOver;
            }
            listen(m_serverName);
            return Start::Run;
        }
        if (ownWindow && !links) {
            m_takeOver.start();
            return Start::Run;
        }
        // The primary takes the lock a moment before it listens: retry briefly
        const int left = std::max(kRetryMs, timeoutMs - static_cast<int>(timer.elapsed()));
        switch (sendTo(m_serverName, args, left)) {
        case Sent::Taken:
            return Start::HandedOver;
        case Sent::NoAnswer:
            return Start::NoAnswer;
        case Sent::NobodyThere:
            QThread::msleep(kRetryMs);
            break;
        }
    } while (timer.elapsed() < timeoutMs);
    return Start::NoAnswer;
}

void SingleInstance::startScriptWindow()
{
    m_scriptWindow = true;
    if (!tryBecomeScriptWindow())
        m_takeOver.start();
}

bool SingleInstance::tryBecomePrimary()
{
    // The lock decides, not the socket: a crashed GUI leaves a socket file behind on
    // Unix, and two starts at once would both find no server to talk to.
    if (!m_lock.tryLock(0))
        return false;
    listen(m_serverName);
    return true;
}

bool SingleInstance::forwardToPrimary(const QStringList& args, int timeoutMs) const
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        const int left = std::max(kRetryMs, timeoutMs - static_cast<int>(timer.elapsed()));
        const Sent sent = sendTo(m_serverName, args, left);
        if (sent != Sent::NobodyThere)
            return sent == Sent::Taken;
        QThread::msleep(kRetryMs);
    }
    return false;
}

QStringList SingleInstance::absoluteArgs(const QStringList& args)
{
    QStringList result;
    result.reserve(args.size());
    for (const QString& arg : args) {
        // A relative .nzb path means nothing in the other process's working dir
        const QFileInfo info(arg);
        if (!arg.contains(QStringLiteral("://")) && info.isRelative() && info.exists())
            result << info.absoluteFilePath();
        else
            result << arg;
    }
    return result;
}

bool SingleInstance::hasLinks(const QStringList& args)
{
    // A Linux dock icon starts us with the bare marker: a plain start
    const QString marker = QStringLiteral("--") + QLatin1String(gui::FileAssociation::kShellOpenOption);
    return std::ranges::any_of(args, [&marker](const QString& a) { return a != marker; });
}

bool SingleInstance::tryBecomeScriptWindow()
{
    if (!m_scriptLock.tryLock(0))
        return false;
    listen(m_scriptName);
    return true;
}

void SingleInstance::listen(const QString& name)
{
    m_server = std::make_unique<QLocalServer>();
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    QLocalServer::removeServer(name);   // leftover of a crash
    if (!m_server->listen(name)) {
        // The lock is still ours. Later starts just cannot reach us.
        logWarning(QStringLiteral("Single instance: cannot listen on %1: %2")
                       .arg(name, m_server->errorString()));
        return;
    }
    connect(m_server.get(), &QLocalServer::newConnection, this, &SingleInstance::onNewConnection);
}

SingleInstance::Sent SingleInstance::sendTo(const QString& name, const QStringList& args, int timeoutMs)
{
#ifdef Q_OS_WIN
    // We were started by the user and may take the foreground; let the running window
    // have it, or Windows only flashes its taskbar button.
    ::AllowSetForegroundWindow(ASFW_ANY);
#endif

    QByteArray payload;
    {
        QDataStream out(&payload, QIODevice::WriteOnly);
        out.setVersion(QDataStream::Qt_6_0);
        out << args << qEnvironmentVariable("XDG_ACTIVATION_TOKEN");
    }

    QElapsedTimer timer;
    timer.start();
    const auto left = [&] { return std::max(kRetryMs, timeoutMs - static_cast<int>(timer.elapsed())); };

    QLocalSocket socket;
    socket.connectToServer(name);
    if (!socket.waitForConnected(500))
        return Sent::NobodyThere;
    QDataStream out(&socket);
    out.setVersion(QDataStream::Qt_6_0);
    out << payload;
    if (!socket.waitForBytesWritten(left()))
        return Sent::NoAnswer;
    // The ack says the window read it, so the links are not lost with us
    while (socket.bytesAvailable() < 1) {
        if (!socket.waitForReadyRead(left()))
            return Sent::NoAnswer;
    }
    char ack = 0;
    return socket.getChar(&ack) && ack == kAck ? Sent::Taken : Sent::NoAnswer;
}

void SingleInstance::onNewConnection()
{
    while (QLocalSocket* socket = m_server->nextPendingConnection()) {
        connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
            QDataStream in(socket);
            in.setVersion(QDataStream::Qt_6_0);
            in.startTransaction();
            QByteArray payload;
            in >> payload;
            if (!in.commitTransaction())
                return;   // more to come

            QStringList args;
            QString token;
            QDataStream inner(payload);
            inner.setVersion(QDataStream::Qt_6_0);
            inner >> args;
            if (!inner.atEnd())
                inner >> token;
            socket->putChar(kAck);
            socket->flush();
            socket->disconnectFromServer();
            m_pending.emplaceBack(args, token);
            deliverPending();
        });
    }
}

void SingleInstance::connectNotify(const QMetaMethod& signal)
{
    // Queued: the receiver may still be setting up
    if (signal == QMetaMethod::fromSignal(&SingleInstance::activationRequested))
        QMetaObject::invokeMethod(this, &SingleInstance::deliverPending, Qt::QueuedConnection);
}

void SingleInstance::deliverPending()
{
    if (!isSignalConnected(QMetaMethod::fromSignal(&SingleInstance::activationRequested)))
        return;
    for (const auto& [args, token] : std::exchange(m_pending, {}))
        emit activationRequested(args, token);
}

} // namespace eMule
