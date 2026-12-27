/// @file DaemonApiBackend.cpp
/// @brief The daemon-side half of the REST API — implementation.

#include "DaemonApiBackend.h"

#include "BtBridge.h"
#include "CoreNotifierBridge.h"
#include "DaemonApp.h"
#include "DownloadMover.h"
#include "Ed3kFriendsBridge.h"
#include "Ed3kUploadsBridge.h"
#include "IpcClientHandler.h"
#include "IpcServer.h"
#include "app/AppContext.h"
#include "net/ClientUDPSocket.h"
#include "net/ListenSocket.h"
#include "search/SearchFile.h"

#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#endif

#include <QCborArray>
#include <QCoreApplication>
#include <QTimer>

namespace eMule {

DaemonApiBackend::DaemonApiBackend(IpcServer* ipcServer)
    : m_ipcServer(ipcServer)
{
}

QList<ApiBackend::LogRecord> DaemonApiBackend::logs(qint64 sinceId) const
{
    QList<LogRecord> out;
    for (const auto& entry : DaemonApp::logsSince(sinceId)) {
        out.append({static_cast<qint64>(entry.id), entry.category, static_cast<int>(entry.severity),
                    entry.message, entry.timestamp});
    }
    return out;
}

QJsonArray DaemonApiBackend::categories() const
{
    return IpcClientHandler::categoryList().toJsonArray();
}

ops::Status DaemonApiBackend::setCategories(const QJsonArray& categories)
{
    const ops::Status st = IpcClientHandler::storeCategories(QCborArray::fromJsonArray(categories));
    if (st.ok() && m_ipcServer)
        m_ipcServer->notifyCategoriesChanged();
    return st;
}

ApiBackend::PrefApplyReport DaemonApiBackend::applyPreferences(const PrefChanges& changes)
{
    const IpcClientHandler::PrefApplyOutcome outcome =
        IpcClientHandler::applyPreferenceChanges(changes);
    PrefApplyReport report;
    report.ports = outcome.ports;
    report.network = outcome.network;
    // Same as the SetPreferences reply: where the sockets are, not the prefs
    report.tcpPort = theApp.listenSocket && theApp.listenSocket->isListening()
        ? theApp.listenSocket->connectedPort() : uint16{0};
    report.udpPort = theApp.clientUDP && theApp.clientUDP->isBound()
        ? theApp.clientUDP->connectedPort() : uint16{0};
    if (!outcome.saved)
        report.status = ops::Status::fail(500, QStringLiteral("Could not write preferences.yml"));
    if (!m_ipcServer)
        return report;

    if (outcome.categoriesChanged)
        m_ipcServer->notifyCategoriesChanged();
    // Queued: the web server answering this request may be the thing that restarts.
    QTimer::singleShot(0, m_ipcServer, [server = m_ipcServer, standby = outcome.standbyChanged,
                                        usenet = outcome.usenetChanged,
                                        bt = outcome.btChanged,
                                        ed3k = outcome.ed3kChanged] {
        emit server->webServerConfigChanged();
        if (standby)
            emit server->standbyConfigChanged();
        if (usenet)
            emit server->usenetConfigChanged();
        if (bt)
            emit server->btConfigChanged();
        if (ed3k)
            emit server->ed3kConfigChanged();
    });
    return report;
}

QJsonArray DaemonApiBackend::serverMessages(qint64 sinceId) const
{
    QJsonArray out;
    for (const auto& m : CoreNotifierBridge::serverMessageHistory()) {
        if (m.id > sinceId)
            out.append(QJsonObject{{QStringLiteral("id"), m.id},
                                   {QStringLiteral("kind"), static_cast<int>(m.type)},
                                   {QStringLiteral("text"), m.text}});
    }
    return out;
}

void DaemonApiBackend::addToStats(QCborMap& stats) const
{
    Ed3kUploadsBridge::addToClientStats(stats);
}

void DaemonApiBackend::clearEd3kFriendSlot()
{
    Ed3kFriendsBridge::clearFriendSlot();
}

QString DaemonApiBackend::moveDownload(const QString& network, const QString& id, const QString& folder)
{
    // index = the network number of MoveDownloads
    static const QStringList networks{QStringLiteral("ed2k"), QStringLiteral("ed3k"), QStringLiteral("torrent"),
                                      QStringLiteral("usenet"), QStringLiteral("hoster")};
    return moveDownloads(static_cast<int>(networks.indexOf(network)), {id}, folder).value(0).error;
}

QList<int> DaemonApiBackend::knownTypes(const QStringList& keys) const
{
    QList<int> types = IpcClientHandler::knownTypesOf(keys);
#ifdef EMULE_HAVE_BITTORRENT
    // a listed torrent counts as downloading there, seeding or not
    if (const auto* session = BtBridge::session()) {
        for (qsizetype i = 0; i < keys.size(); ++i) {
            if (!keys.at(i).startsWith(QStringLiteral("bt:")))
                continue;
            if (const auto row = session->torrent(keys.at(i)); row && row->wantedDone)
                types[i] = static_cast<int>(SearchFile::KnownType::Shared);
        }
    }
#endif
    return types;
}

void DaemonApiBackend::sharedFileDeleted(const QString& path)
{
    BtBridge::fileDeleted(path);
}

void DaemonApiBackend::requestShutdown()
{
    // Let the reply out first.
    QTimer::singleShot(250, QCoreApplication::instance(), &QCoreApplication::quit);
}

void DaemonApiBackend::requestRestart()
{
    // Let the reply out first; the GUIs hear of it from DaemonApp
    QTimer::singleShot(250, QCoreApplication::instance(), &DaemonApp::requestRestart);
}

} // namespace eMule
