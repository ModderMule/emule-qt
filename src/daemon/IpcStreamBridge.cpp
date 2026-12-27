#include "IpcStreamBridge.h"

#include "ArchiveCopies.h"
#include "DaemonApp.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kTunnelBridge.h"
#include "Ed3kUploadsBridge.h"
#include "IpcServer.h"
#include "SingleTransfer.h"

#include "app/AppContext.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "ipc/IpcTls.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/DiskPool.h"
#include "utils/OtherFunctions.h"
#include "webserver/WebServer.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QMutex>
#include <QNetworkInterface>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace eMule::IpcStreamBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

constexpr int kWaitPollMs = 250;
constexpr qint64 kWaitMaxMs = 15000;
constexpr int kMaxJobFiles = 20000;   ///< looked at in a finished job's folder
constexpr int kMaxPicked = 200;

/// One file to read from, looked up anew for each request: a download may finish or go
struct Source {
    bool found = false;
    QString name;
    QString path;
    qint64 size = 0;
    qint64 availableEnd = 0;   ///< readable up to here (seeking on and unfinished)
    bool complete = false;
    bool seekable = false;     ///< bytes are waited for and fetched first
    bool statIt = false;       ///< size not read yet: the pool does (measured)
    QString job;               ///< of another network: `path` may be a folder, the pool picks the file
    QStringList files;         ///< ... or one of these
};

Source fromFile(const QString& path, const QString& name, bool complete)
{
    Source s;
    s.found = !path.isEmpty();
    s.path = path;
    s.name = name;
    s.complete = complete;
    s.statIt = s.found;
    return s;
}

/// The file of a finished job to play: its largest. Kept per job, a stream asks per chunk; pool
QString mainFileOf(const Source& s)
{
    static QMutex mutex;
    static QHash<QString, QString> picked;
    {
        const QMutexLocker lock(&mutex);
        if (const QString known = picked.value(s.job); !known.isEmpty() && QFileInfo(known).isFile())
            return known;
    }
    QString best;
    qint64 size = -1;
    const auto look = [&](const QFileInfo& fi) {
        if (fi.isFile() && fi.size() > size) {
            best = fi.filePath();
            size = fi.size();
        }
    };
    for (const QString& path : s.files.isEmpty() ? QStringList{s.path} : s.files) {
        if (!QFileInfo(path).isDir()) {
            look(QFileInfo(path));
            continue;
        }
        QDirIterator it(path, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
        for (int n = 0; n < kMaxJobFiles && it.hasNext(); ++n)
            look(it.nextFileInfo());
    }
    const QMutexLocker lock(&mutex);
    if (picked.size() >= kMaxPicked)
        picked.clear();
    picked.insert(s.job, best);
    return best;
}

/// Reads what fromFile() left out; pool
void measure(Source& s)
{
    if (!std::exchange(s.statIt, false))
        return;
    if (!s.job.isEmpty()) {
        s.path = mainFileOf(s);
        s.name = QFileInfo(s.path).fileName();
    }
    const QFileInfo fi(s.path);
    s.found = fi.exists();
    s.size = s.found ? fi.size() : 0;
    s.availableEnd = s.size;
}

/// ed3k download by its 64-hex root
Source ed3kSource(const QString& root, qint64 offset, bool seeking)
{
    if (seeking) {
        const UsenetStreamSource src = Ed3kDownloadsBridge::streamFrom(root, offset, true);
        if (src.found && !src.pieces.isEmpty()) {
            Source s;
            s.found = true;
            s.name = src.fileName;
            s.path = src.pieces.first().path;
            s.size = src.totalSize;
            s.availableEnd = src.complete ? src.totalSize : src.availableEnd;
            s.complete = src.complete;
            s.seekable = !src.complete;
            return s;
        }
    }
    QString path;
    QString name;
    if (Ed3kDownloadsBridge::fileOf(root, path, name))
        return fromFile(path, name, false);
    // a shared file someone gets from us
    return Ed3kUploadsBridge::fileOf(root, path, name) ? fromFile(path, name, true) : Source{};
}

/// A finished torrent, Usenet or hoster job by its row's `root` (SingleTransfer::keyOf)
Source jobSource(const QString& key)
{
    const auto job = SingleTransfer::find(key);
    if (!job || job->state != SingleTransfer::RowState::Complete)
        return {};
    Source s = fromFile(job->path, job->name, true);
    s.job = key;
    s.files = job->files;
    return s;
}

/// eD2K download or any shared file by its 32-hex hash (WebServer::handlePreviewStream)
Source ed2kSource(const QString& hex, qint64 offset, bool seeking)
{
    std::array<uint8, 16> hash{};
    if (decodeBase16(hex, hash.data(), hash.size()) != hash.size())
        return {};
    if (theApp.downloadQueue) {
        if (PartFile* pf = theApp.downloadQueue->fileByID(hash.data())) {
            const bool complete = pf->status() == PartFileStatus::Complete;
            if (complete && !pf->filePath().isEmpty())
                return fromFile(pf->filePath(), pf->fileName(), true);
            if (seeking) {
                Source s;
                s.found = true;
                s.name = pf->fileName();
                s.path = pf->dataFilePath();
                s.size = static_cast<qint64>(static_cast<uint64>(pf->fileSize()));
                s.availableEnd = static_cast<qint64>(pf->playFrom(static_cast<uint64>(std::max<qint64>(offset, 0))));
                s.seekable = true;
                return s;
            }
            return fromFile(pf->dataFilePath(), pf->fileName(), false);
        }
    }
    if (theApp.sharedFileList) {
        if (const KnownFile* kf = theApp.sharedFileList->getFileByID(hash.data()))
            return fromFile(kf->filePath(), kf->fileName(), true);
    }
    return {};
}

Source resolve(const QString& id, qint64 offset, const QObject* owner)
{
    if (ArchiveCopies::isId(id)) {
        const auto path = ArchiveCopies::find(id, owner);
        return path ? fromFile(*path, QFileInfo(*path).fileName(), true) : Source{};
    }
    const bool seeking = thePrefs.downloadSeeking();
    if (id.size() == 64)
        return ed3kSource(id, offset, seeking);
    if (id.size() == 32)
        return ed2kSource(id, offset, seeking);
    return SingleTransfer::isKey(id) ? jobSource(id) : Source{};
}

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

IpcMessage statAnswer(int seqId, const Source& s)
{
    if (!s.found)
        return failure(seqId, QStringLiteral("File not found"));
    return IpcMessage::makeResult(seqId, true, QCborMap{
        {QStringLiteral("name"), s.name},
        {QStringLiteral("size"), s.size},
        {QStringLiteral("complete"), s.complete},
        {QStringLiteral("seekable"), s.seekable},
    });
}

IpcMessage dataAnswer(int seqId, const Source& s, const QByteArray& data, bool waiting = false)
{
    QCborMap m{
        {QStringLiteral("data"), data},
        {QStringLiteral("size"), s.size},
        {QStringLiteral("availableEnd"), s.availableEnd},
        {QStringLiteral("complete"), s.complete},
    };
    if (waiting)
        m.insert(QStringLiteral("waiting"), true);
    return IpcMessage::makeResult(seqId, true, m);
}

/// Builds the answer in the pool, sends it on the core thread while @p owner lives
template <typename Make>
void answerFromPool(QObject* owner, const Reply& reply, Make make)
{
    diskPool().start([guard = QPointer(owner), reply, make = std::move(make)] {
        auto answer = make();
        postToMainThread([guard, reply, answer = std::move(answer)] {
            if (guard)
                reply(answer);
        });
    });
}

void handleStat(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    const Source s = resolve(msg.fieldString(0), 0, owner);
    if (!s.statIt) {
        reply(statAnswer(msg.seqId(), s));
        return;
    }
    answerFromPool(owner, reply, [s, seqId = msg.seqId()] {
        Source m = s;
        measure(m);
        return statAnswer(seqId, m);
    });
}

/// Reads up to @p len bytes at @p offset in the pool
void readAndReply(const Source& source, qint64 offset, qint64 len, int seqId, QObject* owner, const Reply& reply)
{
    answerFromPool(owner, reply, [source, offset, len, seqId] {
        Source s = source;
        measure(s);
        if (!s.found)
            return failure(seqId, QStringLiteral("File not found"));
        const qint64 readable = s.availableEnd - offset;
        if (readable <= 0)   // past the end: empty, not an error (a player probing the tail)
            return dataAnswer(seqId, s, {}, s.size <= 0);
        QFile f(s.path);
        if (!f.open(QIODevice::ReadOnly))
            return failure(seqId, f.errorString());
        if (!f.seek(offset))
            return failure(seqId, QStringLiteral("Seek failed"));
        return dataAnswer(seqId, s, f.read(std::min(len, readable)));
    });
}

/// State of one ReadStream that waits for its bytes
struct Wait {
    QString id;
    qint64 offset = 0;
    qint64 len = 0;
    int seqId = 0;
    QElapsedTimer clock;
};

void tryRead(const std::shared_ptr<Wait>& w, QObject* owner, const Reply& reply)
{
    const Source s = resolve(w->id, w->offset, owner);
    if (!s.found) {
        reply(failure(w->seqId, QStringLiteral("File not found")));
        return;
    }
    if (s.statIt) {
        readAndReply(s, w->offset, w->len, w->seqId, owner, reply);
        return;
    }
    if (w->offset >= s.size && s.size > 0) {
        // past the end: empty, not an error (a player probing the tail)
        reply(dataAnswer(w->seqId, s, {}));
        return;
    }
    if (s.availableEnd > w->offset) {
        readAndReply(s, w->offset, w->len, w->seqId, owner, reply);
        return;
    }
    if (!s.seekable || w->clock.elapsed() >= kWaitMaxMs) {
        reply(dataAnswer(w->seqId, s, {}, true));
        return;
    }
    // bytes asked for first (playFrom); look again soon
    QTimer::singleShot(kWaitPollMs, owner, [w, owner, reply] { tryRead(w, owner, reply); });
}

void handleRead(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    auto w = std::make_shared<Wait>();
    w->id = msg.fieldString(0);
    w->offset = std::max<qint64>(msg.fieldInt(1), 0);
    w->len = std::clamp<qint64>(msg.fieldInt(2), 1, kMaxChunk);
    w->seqId = msg.seqId();
    w->clock.start();
    tryRead(w, owner, reply);
}

void handleIdentity(const IpcMessage& msg, const Reply& reply)
{
    QString fp;
    if (auto* da = DaemonApp::instance(); da && da->ipcServer()) {
        const QSslCertificate cert = da->ipcServer()->tlsCertificate();
        if (!cert.isNull())
            fp = Ipc::certFingerprint(cert);
    }
    // field 0: a pair secret for the ed3k tunnel is wanted (the QR code of PhonePairDialog)
    QCborMap out = Ed3kTunnelBridge::identity(msg.fieldBool(0));
    out.insert(QStringLiteral("fingerprint"), fp);
    out.insert(QStringLiteral("port"), static_cast<qint64>(thePrefs.ipcPort()));
    reply(IpcMessage::makeResult(msg.seqId(), true, out));
}

/// Where a browser elsewhere may reach the web interface: LAN addresses, then the public ones
/// the ed3k node learned (a VPN's or the router's: a port forward decides)
QCborArray webHosts(const QHostAddress& listen)
{
    if (listen.isLoopback())
        return {};
    const bool all = listen.isNull() || listen == QHostAddress::Any || listen == QHostAddress::AnyIPv4
                  || listen == QHostAddress::AnyIPv6;
    if (!all)
        return {listen.toString()};
    QStringList out;
    for (const QNetworkInterface& nic : QNetworkInterface::allInterfaces()) {
        const auto flags = nic.flags();
        if (!flags.testFlag(QNetworkInterface::IsUp) || !flags.testFlag(QNetworkInterface::IsRunning)
            || flags.testFlag(QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry& entry : nic.addressEntries())
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol && !entry.ip().isLinkLocal())
                out.append(entry.ip().toString());   // Tailscale & co. (100.64/10) too
    }
    for (const QCborValue& ep : Ed3kTunnelBridge::identity(false).value(QStringLiteral("endpoints")).toArray()) {
        const QString text = ep.toString();
        QString host = text.left(text.lastIndexOf(u':'));
        host.remove(u'[').remove(u']');
        out.append(host);
    }
    out.removeDuplicates();
    return QCborArray::fromStringList(out);
}

void handleWebAccess(const IpcMessage& msg, const Reply& reply)
{
    auto* da = DaemonApp::instance();
    WebServer* web = da ? da->webServer() : nullptr;
    const auto [id, secret] = web ? web->issueLoginTicket() : std::pair<QByteArray, QByteArray>();
    QCborMap out;
    out.insert(QStringLiteral("enabled"), !id.isEmpty());
    out.insert(QStringLiteral("port"), static_cast<qint64>(id.isEmpty() ? thePrefs.webServerPort() : web->port()));
    if (!id.isEmpty()) {
        const QString listen = web->config().listenAddress;
        out.insert(QStringLiteral("https"), web->isHttps());
        out.insert(QStringLiteral("listen"), listen);
        out.insert(QStringLiteral("hosts"), webHosts(QHostAddress(listen)));
        out.insert(QStringLiteral("id"), QString::fromLatin1(id));
        out.insert(QStringLiteral("secret"), QString::fromLatin1(secret));
    }
    reply(IpcMessage::makeResult(msg.seqId(), true, out));
}

} // namespace

bool handleRequest(const IpcMessage& msg, QObject* owner, const Reply& reply)
{
    switch (msg.type()) {
    case IpcMsgType::StatStream:     handleStat(msg, owner, reply); return true;
    case IpcMsgType::ReadStream:     handleRead(msg, owner, reply); return true;
    case IpcMsgType::GetIpcIdentity: handleIdentity(msg, reply); return true;
    case IpcMsgType::GetWebAccess:   handleWebAccess(msg, reply); return true;
    default:                         return false;
    }
}

} // namespace eMule::IpcStreamBridge
