#include "pch.h"
/// @file WebServer.cpp
/// @brief JSON REST API + template web server — implementation.

#include "webserver/WebServer.h"
#include "net/BindAddress.h"
#include "net/ListenConflict.h"
#include "webserver/ApiBackend.h"
#include "webserver/JsonSerializers.h"
#include "webserver/ApiEventHub.h"
#include "webserver/FormParts.h"
#include "webserver/WebSessionManager.h"
#include "webserver/WebTemplateEngine.h"

#include "app/AppConfig.h"
#include "crypto/SecretCompare.h"
#include "app/TranslationRouter.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "media/ContainerSniffer.h"
#include "media/PreviewGapFiller.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "search/ConfidenceText.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "search/SearchStarter.h"
#include "app/AppContext.h"
#include "app/CoreOps.h"
#include "transfer/Scheduler.h"
#include "search/SearchParams.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/SaveFolderSpace.h"
#include "stats/Statistics.h"
#include "stats/StatsHistory.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "kademlia/Kademlia.h"
#include "utils/PrefetchFileDevice.h"
#include "utils/CreditsText.h"
#include "utils/DateTimeText.h"
#include "utils/HosterLinkPrivacy.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/PathUtils.h"
#include "utils/PathTree.h"
#include "utils/ShareRatio.h"
#include "utils/StringUtils.h"
#include "utils/UsenetDisplay.h"
#include "utils/ArgStr.h"

#include <QCborArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpServer>
#include <QHttpServerConfiguration>
#include <QHttpServerRequest>
#include <QHttpServerResponder>
#include <QHttpServerResponse>
#include <QHttpServerRouterRule>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMimeDatabase>
#include <QPointer>
#include <QPromise>
#include <QRegularExpression>
#include <QSet>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QSslSocket>
#include <QTcpServer>
#include <QThreadPool>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

#include <algorithm>
#include <ranges>
#include <limits>
#include <chrono>
#include <cstring>

namespace eMule {

// ---------------------------------------------------------------------------
// Auth check result
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// JSON error / success helpers
// ---------------------------------------------------------------------------

namespace {

/// Ceiling on one preview response body.
///
/// The body is built in memory, and a player opens a stream with
/// `Range: bytes=0-` — "send me the lot". Uncapped, that is an allocation the
/// size of the file, which for a Usenet release is tens of gigabytes and for a
/// large ED2K download is several. Answering with less than was asked for is
/// ordinary HTTP; the player re-requests from where the Content-Range left off.
///
/// 4 MiB is roughly a player's own read-ahead, so it does not add round trips
/// that matter.
constexpr qint64 kPreviewChunkBytes = 4 * 1024 * 1024;

/// How long a Usenet preview request waits for the bytes it asked for before
/// giving up. Playback catching up with the write head is normal and recovers
/// in a second or two; a seek far past it never will, and this is what turns
/// that into a prompt failure instead of a hung player.
constexpr int kStreamWaitMs = 15000;

/// Poll period while waiting. Matched to UsenetQueue's own tick, so a wait never
/// costs more wake-ups than the scheduler it is waiting on.
constexpr int kStreamPollMs = 250;

/// How old the size of a file still growing may be (cachedFileSize)
constexpr qint64 kSizeFreshMs = 1000;

/// The same wait for an eD2K/ed3k/BitTorrent/hoster download with seeking on. Longer: a seek
/// starts a part from scratch, and its first block comes from a peer that may
/// first have to be asked.
constexpr int kDownloadStreamWaitMs = 60000;

/// Nobody sent for this long: a player gets the holes made passable instead of waiting
/// (IdleHoles)
constexpr int kIdleFillMs = 3000;

/// A single-range header: `bytes=N-[M]`, or the last N bytes as `bytes=-N`.
struct ByteRange {
    qint64 first = 0;    ///< unused for a suffix
    qint64 last = -1;    ///< -1: open end
    qint64 suffix = -1;  ///< >= 0: that many bytes from the end

    /// First byte asked for in a file of @p size; at @p size for `bytes=-0`
    [[nodiscard]] qint64 startIn(qint64 size) const
    {
        return suffix < 0 ? first : size - qMin(suffix, size);
    }

    /// Last byte asked for, clamped to the file (RFC 9110 §14.1.2)
    [[nodiscard]] qint64 endIn(qint64 size) const
    {
        return suffix >= 0 || last < 0 ? size - 1 : qMin(last, size - 1);
    }
};

/// Several ranges are refused: a player never sends them, and a partly-correct
/// multipart answer is worse than a 416.
/// Stremio sends `bytes=-65390-145`: taken as the suffix it starts with.
[[nodiscard]] std::optional<ByteRange> parseRange(const QByteArray& header)
{
    static const QRegularExpression rx(QStringLiteral("^bytes=(?:(\\d+)-(\\d*)|-(\\d+)(?:-\\d*)?)$"));
    const auto m = rx.match(QString::fromLatin1(header));
    if (!m.hasMatch())
        return std::nullopt;
    // more than 64 bits: more than any file
    auto number = [&m](int group) {
        bool ok = false;
        const qint64 n = m.captured(group).toLongLong(&ok);
        return ok ? n : std::numeric_limits<qint64>::max();
    };
    ByteRange r;
    if (m.hasCaptured(3)) {
        r.suffix = number(3);
        return r;
    }
    r.first = qMin(number(1), kStreamSizeProbe);    // past any file: 416, moves no download
    if (!m.captured(2).isEmpty())
        r.last = number(2);
    return r;
}

/// The size a suffix range counts back from, as planRange takes it; 0 = not known (yet)
[[nodiscard]] qint64 sizeOfSource(const UsenetStreamSource& src)
{
    if (src.totalSize > 0)
        return src.totalSize;
    if (src.pieces.size() == 1 && src.pieces.first().length <= 0)
        return qMax<qint64>(0, cachedFileSize(src.pieces.first().path, kSizeFreshMs).value_or(0)
                                   - src.pieces.first().fileOffset);
    return 0;
}

[[nodiscard]] QHttpServerResponse rangeNotSatisfiable(qint64 fileSize)
{
    QHttpServerResponse err(QByteArrayLiteral("text/plain"),
        QByteArrayLiteral("Range Not Satisfiable"),
        static_cast<QHttpServerResponse::StatusCode>(416));
    auto h = err.headers();
    h.append(QByteArrayLiteral("Content-Range"),
             QStringLiteral("bytes */%1").arg(qMax(qint64(0), fileSize)));
    err.setHeaders(std::move(h));
    return err;
}

/// @p want bytes of the logical file at @p from, stitched across @p pieces; short
/// at a gap in the map or an unreadable file. Pool-safe. A piece with no length
/// runs to the end of its file.
QByteArray readPieces(const QList<UsenetStreamPiece>& pieces, qint64 from, qint64 want)
{
    QByteArray data;
    data.reserve(want);
    for (const UsenetStreamPiece& p : pieces) {
        const qint64 pos = from + data.size();
        if (data.size() >= want)
            break;
        const qint64 length = p.length > 0 ? p.length : std::numeric_limits<qint64>::max() / 2;
        if (p.virtualOffset + length <= pos)
            continue;
        if (p.virtualOffset > pos)
            break;                  // a gap in the map
        QFile file(p.path);
        if (!openReadShared(file))  // a moved .part can still go (#187)
            break;
        const qint64 into = pos - p.virtualOffset;
        if (!file.seek(p.fileOffset + into))
            break;
        const QByteArray chunk = file.read(qMin(want - data.size(), length - into));
        if (chunk.isEmpty())
            break;
        data.append(chunk);
    }
    return data;
}

/// A file as it is on disk, holes read as zeros; not found when it is missing or empty.
/// Slow drive not heard from yet: found with nothing available, the caller polls again
UsenetStreamSource wholeFileSource(const QString& path, const QString& fileName)
{
    UsenetStreamSource src;
    if (path.isEmpty())
        return src;
    const auto size = cachedFileSize(path);
    if (size && *size <= 0)
        return src;
    src.found = true;
    src.fileName = fileName;
    src.totalSize = size.value_or(0);   // 0: a piece to the end of the file
    src.availableEnd = src.totalSize;
    src.pieces = {{path, 0, 0, src.totalSize}};
    return src;
}

/// The body of a preview answer: a window of a file that may still be downloading (#279).
///
/// Sent with the window's full length as Content-Length, so a player that opened
/// without a Range (GStreamer) learns the real size instead of one 4 MiB slice.
/// Reads ahead on the pool what @p probe says is on disk; at the write head it
/// polls @p probe at the read offset (which also renews a download's stream focus
/// or a Usenet boost) and hands out more once it is there. No bytes for @p waitMs
/// while the download gains none either, or the file gone: ends short and calls
/// @p giveUp, which drops the connection.
/// The last kReserve bytes before a hole go out one per poll: VLC reads ahead in a
/// thread that takes a seek only between two reads, so a read held at the hole hung
/// every later seek, into downloaded parts too.
/// With idleGaps from the probe the holes are read through a PreviewGapFiller.
/// Not sequential: QHttpServerResponder sends size() as Content-Length and waits
/// for readyRead while a read returns 0.
class PreviewStreamDevice : public QIODevice     // no Q_OBJECT: adds no signals
{
public:
    using Probe = std::function<UsenetStreamSource(qint64 offset)>;

    static constexpr qint64 kChunk = 256 * 1024;
    static constexpr qint64 kAhead = 1024 * 1024;
    static constexpr qint64 kReserve = 64 * 1024;   ///< 4.5 h at one byte per poll

    PreviewStreamDevice(Probe probe, UsenetStreamSource now, qint64 start, qint64 length,
                        qint64 fileSize, int waitMs, QString what, std::function<void()> giveUp)
        : m_probe(std::move(probe)), m_src(std::move(now)), m_start(start), m_length(length),
          m_fileSize(fileSize), m_waitMs(waitMs), m_what(std::move(what)), m_giveUp(std::move(giveUp)),
          m_progress(m_src.progress)
    {
        m_poll.setInterval(kStreamPollMs);
        QObject::connect(&m_poll, &QTimer::timeout, &m_poll, [this] { onPoll(); });
        m_sinceProbe.start();
    }

    bool open(OpenMode mode) override
    {
        const bool ok = QIODevice::open(mode | QIODevice::Unbuffered);
        requestMore();
        return ok;
    }

    /// The window, sent as Content-Length
    qint64 size() const override { return m_length; }
    bool isSequential() const override { return false; }
    qint64 bytesAvailable() const override { return qBound<qint64>(0, giveEnd() - givePos(), buffered()); }
    bool atEnd() const override { return (m_failed && bytesAvailable() == 0) || pos() >= m_length; }

    /// Forward only: nothing behind is kept
    bool seek(qint64 pos) override { return pos == this->pos() && QIODevice::seek(pos); }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        const qint64 n = qMin(maxSize, bytesAvailable());
        std::memcpy(data, m_buf.constData() + m_bufPos, static_cast<size_t>(n));
        m_bufPos += n;
        if (m_bufPos == m_buf.size()) {
            m_buf.clear();
            m_bufPos = 0;
        }
        requestMore();
        return n;
    }

    qint64 writeData(const char*, qint64) override { return -1; }

private:
    [[nodiscard]] qint64 readHead() const { return m_start + m_fetched; }
    [[nodiscard]] qint64 buffered() const { return m_buf.size() - m_bufPos; }

    /// Next byte of the file to hand out
    [[nodiscard]] qint64 givePos() const { return readHead() - buffered(); }

    /// Handed out up to here: all that is read, less the reserve before a hole
    [[nodiscard]] qint64 giveEnd() const
    {
        const qint64 end = contentEnd();
        if (m_failed || end >= m_start + m_length)
            return readHead();
        return qMin(readHead(), qMax(end - kReserve, m_trickledTo));
    }

    /// Where the content stops as last probed; 0 = the caller tracks no holes
    [[nodiscard]] qint64 contentEnd() const
    {
        return m_src.availableEnd > 0 ? qMin(m_src.availableEnd, m_fileSize) : m_fileSize;
    }

    void requestMore()
    {
        if (m_reading || m_failed || m_fetched >= m_length || buffered() >= kAhead)
            return;
        // renew the stream focus / boost while the player reads
        if (m_sinceProbe.hasExpired(kStreamPollMs) && !reprobe())
            return;
        const qint64 at = readHead();
        if (at >= contentEnd()) {
            startWaiting();
            return;
        }
        m_poll.stop();
        m_reading = true;
        const qint64 want = qMin(qMin(kChunk, contentEnd() - at), m_length - m_fetched);
        if (m_src.idleGaps.isEmpty() || m_src.pieces.size() != 1)
            m_filler.reset();
        else if (!m_filler || m_filler->gaps() != m_src.idleGaps || m_filler->path() != m_src.pieces.first().path)
            m_filler = std::make_shared<PreviewGapFiller>(m_src.pieces.first().path, m_fileSize, m_src.idleGaps);
        // one read at a time (m_reading), so the filler is never shared
        QThreadPool::globalInstance()->start([self = QPointer<QObject>(&m_poll), pieces = m_src.pieces,
                                              filler = m_filler, at, want] {
            QByteArray data = filler ? filler->read(at, want) : readPieces(pieces, at, want);
            QMetaObject::invokeMethod(QCoreApplication::instance(), [self, data = std::move(data)] {
                if (self)
                    static_cast<PreviewStreamDevice*>(self->parent())->onRead(data);
            });
        });
    }

    void onRead(const QByteArray& data)
    {
        m_reading = false;
        if (m_failed)
            return;
        if (data.isEmpty()) {
            // not on disk after all (flush pending, file moved): wait for a fresh probe
            m_src.availableEnd = readHead();
            startWaiting();
            return;
        }
        m_waiting = false;
        if (m_bufPos > 0) {
            m_buf.remove(0, m_bufPos);
            m_bufPos = 0;
        }
        m_buf.append(data);
        m_fetched += data.size();
        emit readyRead();
        requestMore();
    }

    /// False: the file is gone or will never stream, and the stream has ended
    bool reprobe()
    {
        m_src = m_probe(readHead());
        m_sinceProbe.restart();
        // the download moves on: the stall clock starts over (no cut while it does)
        if (m_src.progress > m_progress) {
            m_progress = m_src.progress;
            if (m_waiting)
                m_stall = QDeadlineTimer(m_waitMs);
        }
        if (!m_src.found || !m_src.notSeekableReason.isEmpty()) {
            fail(m_src.found ? m_src.notSeekableReason : QStringLiteral("file gone"));
            return false;
        }
        return true;
    }

    void startWaiting()
    {
        // the stall clock runs from the first wait without bytes, not per poll
        if (!m_waiting) {
            m_waiting = true;
            m_stall = QDeadlineTimer(m_waitMs);
        }
        if (!m_poll.isActive())
            m_poll.start();
    }

    void onPoll()
    {
        if (m_reading || m_failed)
            return;
        if (!reprobe())
            return;
        if (readHead() < contentEnd()) {
            m_poll.stop();
            requestMore();
        } else if (buffered() > 0) {
            // at a hole with some reserve left: no stall yet
            m_stall = QDeadlineTimer(m_waitMs);
            if (bytesAvailable() == 0) {
                m_trickledTo = givePos() + 1;
                emit readyRead();
            }
        } else if (m_stall.hasExpired()) {
            fail(QStringLiteral("timed out waiting for byte %1 (have %2)")
                     .arg(argStr(readHead()), argStr(m_src.availableEnd)));
        }
    }

    /// End short of the promised length; the connection has to go with it, or
    /// the player waits on the rest
    void fail(const QString& why)
    {
        logDebug([&]() -> QString { return QStringLiteral("%1: stream ended at byte %2 of %3 — %4")
                       .arg(argStr(m_what), argStr(readHead()), argStr(m_start + m_length), argStr(why)); });
        m_failed = true;
        m_poll.stop();
        if (bytesAvailable() > 0)
            emit readyRead();   // the reserve
        emit readChannelFinished();
        if (m_giveUp)
            m_giveUp();
    }

    Probe m_probe;
    UsenetStreamSource m_src;        ///< as last probed
    qint64 m_start;                  ///< window start in the file
    qint64 m_length;
    qint64 m_fileSize;
    int m_waitMs;
    QString m_what;
    std::function<void()> m_giveUp;
    std::shared_ptr<PreviewGapFiller> m_filler;   ///< nobody sends: reads the holes
    QByteArray m_buf;
    qint64 m_bufPos = 0;
    qint64 m_fetched = 0;            ///< bytes of the window read so far
    qint64 m_trickledTo = 0;         ///< file offset the reserve is handed out to
    QTimer m_poll{this};             ///< polls at the write head; parent of pool replies
    QElapsedTimer m_sinceProbe;
    QDeadlineTimer m_stall;
    bool m_reading = false;
    bool m_waiting = false;          ///< no bytes since the stall clock started
    bool m_failed = false;
    qint64 m_progress = 0;           ///< download bytes as last probed
};

QHttpServerResponse jsonError(int code, const QString& message)
{
    QJsonObject errObj{
        {QStringLiteral("code"),    code},
        {QStringLiteral("message"), message},
    };
    QJsonObject root{{QStringLiteral("error"), errObj}};

    return QHttpServerResponse(root,
        static_cast<QHttpServerResponse::StatusCode>(code));
}

QHttpServerResponse jsonSuccess(const QJsonObject& data)
{
    return QHttpServerResponse(data);
}

QHttpServerResponse jsonSuccess(const QJsonArray& data)
{
    return QHttpServerResponse(data);
}

/// An already-answered future, for routes that sometimes have to wait.
QFuture<QHttpServerResponse> finishedResponse(QHttpServerResponse&& response)
{
    QPromise<QHttpServerResponse> promise;
    QFuture<QHttpServerResponse> future = promise.future();
    promise.start();
    promise.addResult(std::move(response));
    promise.finish();
    return future;
}

/// A value for a template: element text or a quoted attribute. The engine never
/// scans a value again, so escaping is all it takes.
[[nodiscard]] QString htmlText(const QString& s)
{
    return WebTemplateEngine::htmlEscape(s);
}

/// `lang=` for an <html> element: "de-DE", or "en" for the source language.
[[nodiscard]] QString htmlLangCode(const QString& code)
{
    return code.isEmpty() ? QStringLiteral("en")
                          : QString(code).replace(QLatin1Char('_'), QLatin1Char('-'));
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Unfinished downloads as a player reads them
// ---------------------------------------------------------------------------

void IdleHoles::apply(const QString& key, UsenetStreamSource& src, bool on)
{
    if (src.idleGaps.isEmpty()) {
        m_idle.remove(key);
        return;
    }
    Idle& idle = m_idle[key];
    if (!idle.since.isValid() || idle.progress != src.progress) {
        idle.since.start();
        idle.progress = src.progress;
    }
    if (on && idle.since.hasExpired(kIdleFillMs))
        src.availableEnd = src.totalSize;
    else
        src.idleGaps.clear();
}

UsenetStreamSource ed2kStreamSource(PartFile& f, qint64 offset, bool steer)
{
    UsenetStreamSource src;
    // part file moved or deleted: 404, the GUI tells it
    if (!cachedFileExists(f.dataFilePath()))
        return src;
    src.found = true;
    src.fileName = f.fileName();
    src.totalSize = static_cast<qint64>(static_cast<uint64>(f.fileSize()));
    src.complete = f.status() == PartFileStatus::Complete;
    src.progress = static_cast<qint64>(static_cast<uint64>(f.completedSize()));
    src.availableEnd = static_cast<qint64>(f.playFrom(static_cast<uint64>(qMax<qint64>(0, offset)), steer));
    src.pieces = {{f.dataFilePath(), 0, 0, src.totalSize}};
    if (!src.complete && f.transferringSrcCount() == 0 && !(theApp.jointDatarate && theApp.jointDatarate(f))) {
        for (const Gap& g : f.missingOnDisk())
            src.idleGaps << static_cast<qint64>(g.start) << static_cast<qint64>(g.end);
    }
    return src;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

WebServer::WebServer(QObject* parent)
    : QObject(parent)
{
    buildApiTable();
}

WebServer::~WebServer()
{
    stop();
}

QString WebServer::contentDisposition(QStringView kind, const QString& name)
{
    QString plain;
    plain.reserve(name.size());
    for (const QChar c : name) {
        const char16_t u = c.unicode();
        if (u == u'"' || u == u'\\' || u < 0x20 || u == 0x7f)
            continue;
        plain.append(u >= 0x80 ? QLatin1Char('_') : c);
    }
    return kind.toString() + QStringLiteral("; filename=\"") + plain + QStringLiteral("\"; filename*=UTF-8''")
           + QString::fromLatin1(QUrl::toPercentEncoding(name));
}

QString WebServer::redactedUrl(const QUrl& url)
{
    QUrlQuery query(url);
    if (!query.hasQueryItem(QStringLiteral("token")))
        return url.toString();
    query.removeAllQueryItems(QStringLiteral("token"));
    query.addQueryItem(QStringLiteral("token"), QStringLiteral("***"));
    QUrl copy(url);
    copy.setQuery(query);
    return copy.toString();
}

bool WebServer::isSecretHeader(QStringView name)
{
    return name.compare(QLatin1StringView("cookie"), Qt::CaseInsensitive) == 0
        || name.compare(QLatin1StringView("x-api-key"), Qt::CaseInsensitive) == 0
        || name.compare(QLatin1StringView("authorization"), Qt::CaseInsensitive) == 0;
}

namespace {

/// Stream token scope of a web session.
[[nodiscard]] QString webTokenScope(const QString& sessionId)
{
    return QStringLiteral("web:") + sessionId;
}

/// A page token idles out after this; the GUI's never does.
constexpr std::chrono::minutes kPageTokenIdle{30};

/// Wrong stream tokens forgiven before the back-off starts. More than for a
/// password: a player retries a stale URL a few times on its own.
constexpr int kFreeStreamTokenTries = 10;

/// Request bodies: what anyone may send, and what a session or API key may.
constexpr qint64 kAnonBodyCap = 64 * 1024;
constexpr qint64 kAuthBodyCap = 64 * 1024 * 1024;

/// 429 with Retry-After, for a client that keeps guessing.
[[nodiscard]] QHttpServerResponse tooManyTries(int waitSeconds, const QString& message)
{
    QHttpServerResponse resp = jsonError(429, message);
    QHttpHeaders hdrs = resp.headers();
    hdrs.append(QHttpHeaders::WellKnownHeader::RetryAfter, QByteArray::number(waitSeconds));
    resp.setHeaders(std::move(hdrs));
    return resp;
}

/// First rule of the router: matches any request whose body is over its cap,
/// so nothing behind it ever parses one. Qt has no body limit of its own.
class BodyCapRule : public QHttpServerRouterRule {
public:
    using QHttpServerRouterRule::QHttpServerRouterRule;

    std::function<bool(const QHttpServerRequest&)> tooLarge;

protected:
    bool matches(const QHttpServerRequest& request, QRegularExpressionMatch* match) const override
    {
        return tooLarge && tooLarge(request) && QHttpServerRouterRule::matches(request, match);
    }
};

/// Load certificate and private key. @return empty on success, else what is wrong.
bool tlsBackendServesEcKeys()
{
    return QSslSocket::activeBackend() != QStringLiteral("securetransport");
}

QString loadTlsIdentity(const QString& certPath, const QString& keyPath, QSslConfiguration& out)
{
    if (certPath.isEmpty() || keyPath.isEmpty())
        return QStringLiteral("no certificate or key file is set");

    QFile certFile(certPath);
    if (!certFile.open(QIODevice::ReadOnly))
        return QStringLiteral("the certificate file cannot be read (%1)").arg(certPath);
    QFile keyFile(keyPath);
    if (!keyFile.open(QIODevice::ReadOnly))
        return QStringLiteral("the key file cannot be read (%1)").arg(keyPath);

    const QList<QSslCertificate> chain = QSslCertificate::fromData(certFile.readAll(), QSsl::Pem);
    if (chain.isEmpty() || chain.first().isNull())
        return QStringLiteral("the certificate file holds no PEM certificate");

    // The PEM does not say which algorithm QSslKey should expect
    const QByteArray keyData = keyFile.readAll();
    QSslKey key;
    for (const auto algo : {QSsl::Rsa, QSsl::Ec, QSsl::Dsa}) {
        key = QSslKey(keyData, algo, QSsl::Pem);
        if (!key.isNull())
            break;
    }
    if (key.isNull())
        return QStringLiteral("the key file holds no usable RSA, EC or DSA key");
    // SecureTransport loads an EC key but fails every handshake with it
    if (key.algorithm() == QSsl::Ec && !tlsBackendServesEcKeys())
        return QStringLiteral("the TLS backend (%1) cannot serve an EC key, use an RSA key")
            .arg(QSslSocket::activeBackend());

    out = QSslConfiguration::defaultConfiguration();
    out.setLocalCertificateChain(chain);
    out.setPrivateKey(key);
    return {};
}

} // namespace

bool WebServer::start(const WebServerConfig& config)
{
    if (m_server)
        stop();

    m_config = config;
    m_requestedConfig = config;

    if (!m_config.enabled)
        return false;

    // HTTPS asked for: it is TLS or nothing. Without a usable certificate neither
    // surface is served; the server stays up on loopback for the preview stream only.
    // Built only for HTTPS: constructing one loads the TLS backend and the system
    // CA store, which was most of the daemon's start-up time.
    std::optional<QSslConfiguration> sslConfig;
    if (m_config.httpsEnabled) {
        const QString problem = loadTlsIdentity(m_config.certPath, m_config.keyPath,
                                                sslConfig.emplace());
        if (!problem.isEmpty()) {
            logError(QStringLiteral("WebServer: HTTPS is enabled but %1 — web interface and "
                                    "REST API stay off").arg(problem));
            m_config.httpsEnabled   = false;
            m_config.webUiEnabled   = false;
            m_config.restApiEnabled = false;
            m_config.mcpEnabled     = false;
            m_config.arrApiEnabled  = false;
            m_config.guestEnabled   = false;
            m_config.listenAddress  = QStringLiteral("127.0.0.1");
        }
    }

    // Initialize session manager
    m_sessionManager = std::make_unique<WebSessionManager>(m_config.sessionTimeout);

    // Tokens rotate with every start; a session's go with it.
    m_streamTokens.clear();
    m_guiStreamToken = m_streamTokens.mint(QStringLiteral("gui"), std::chrono::milliseconds::zero());
    m_sessionManager->setSessionEndedHandler([this](const QString& sessionId) {
        m_streamTokens.revokeScope(webTokenScope(sessionId));
        m_notices.erase(sessionId);
        // its event stream too; queued, this may run inside a request
        for (const EventClient& client : m_eventClients) {
            if (client.sessionId == sessionId && client.socket)
                QMetaObject::invokeMethod(client.socket.data(), [socket = client.socket] {
                    if (socket)
                        socket->abort();
                }, Qt::QueuedConnection);
        }
    });

    // Initialize template engine
    m_templateEngine = std::make_unique<WebTemplateEngine>();

    // Asset roots: the user's overrides (config/webserver/), the shipped ones (bundle)
    const QString configDir = m_preferences ? m_preferences->configDir() : QString();
    if (!configDir.isEmpty())
        m_webDataDir = configDir + QStringLiteral("/webserver");
    const QString bundleDir = m_bundleDirOverride.value_or(AppConfig::bundledDataDir());
    m_webBundleDir = bundleDir.isEmpty() ? QString() : bundleDir + QStringLiteral("/webserver");

    // Load template (config/eMule.tmpl by default, else the bundle's)
    QString tmplPath = m_config.templatePath;
    if (tmplPath.isEmpty() && !configDir.isEmpty())
        tmplPath = configDir + QStringLiteral("/eMule.tmpl");
    if (m_config.templatePath.isEmpty() && !QFile::exists(tmplPath) && !bundleDir.isEmpty())
        tmplPath = bundleDir + QStringLiteral("/eMule.tmpl");
    if (QFile::exists(tmplPath))
        m_templateEngine->loadTemplate(tmplPath);

    // A custom template may ship its own assets flat beside the .tmpl; the URL space
    // is flat too, so they resolve by bare name. Custom path only -- the default
    // template lives in configDir, which holds preferences and .dat files and must
    // never become an asset root. Canonical compare, so Config/../Config is caught.
    m_webAssetOverrideDir.clear();
    if (!m_config.templatePath.isEmpty()) {
        const QString dir = QFileInfo(m_config.templatePath).canonicalPath();
        if (!dir.isEmpty() && dir != QFileInfo(configDir).canonicalFilePath())
            m_webAssetOverrideDir = dir;
    }

    // Keyed on the two roots just set, and templatePath is user-editable -- a theme
    // switch comes back through restartWebServer() -> start(), so the memo cannot be
    // allowed to survive. Reset here and not in stop(): stop() early-returns when
    // m_server is null, and ratingSpriteCss() is reachable on a stream token even
    // with the web UI off.
    m_ratingSpriteCss.reset();

    m_server = std::make_unique<QHttpServer>(this);

    // Per client address; Qt answers 429 itself
    QHttpServerConfiguration serverConfig;
    serverConfig.setRateLimitPerSecond(m_config.rateLimitPerSecond);
#if QT_VERSION >= QT_VERSION_CHECK(6, 11, 0)
    serverConfig.setMaximumBodySize(kAuthBodyCap);
#endif
    m_server->setConfiguration(serverConfig);

    registerRoutes();

    // After-request handler: security headers, CORS, then gzip. CORS is opt-in per
    // origin (corsAllowedOrigins); by default nothing here is meant to be read by a
    // page from another origin.
    const bool gzipEnabled = m_config.gzipEnabled;
    const QStringList corsOrigins = m_config.corsAllowedOrigins;
    m_server->addAfterRequestHandler(this,
        [gzipEnabled, corsOrigins](const QHttpServerRequest& req, QHttpServerResponse& resp) {
            {
                QHttpHeaders secHdrs = resp.headers();
                if (!secHdrs.contains(QByteArrayLiteral("X-Content-Type-Options")))
                    secHdrs.append(QByteArrayLiteral("X-Content-Type-Options"), QByteArrayLiteral("nosniff"));
                if (!secHdrs.contains(QByteArrayLiteral("X-Frame-Options")))
                    secHdrs.append(QByteArrayLiteral("X-Frame-Options"), QByteArrayLiteral("DENY"));
                if (!secHdrs.contains(QByteArrayLiteral("Referrer-Policy")))
                    secHdrs.append(QByteArrayLiteral("Referrer-Policy"), QByteArrayLiteral("same-origin"));
                resp.setHeaders(std::move(secHdrs));
            }
            addCorsHeaders(corsOrigins, req, resp);
            if (!gzipEnabled || resp.statusCode() != QHttpServerResponse::StatusCode::Ok)
                return;
            if (!req.headers().combinedValue(QByteArrayLiteral("Accept-Encoding")).contains("gzip"))
                return;
            const auto body = resp.data();
            if (body.size() <= 256)
                return;
            const auto compressed = gzipCompress(body);
            if (compressed.isEmpty() || compressed.size() >= body.size())
                return;

            // The rebuilt response starts with fresh headers; carry over what the
            // handler set (a cookie, cache rules) except the two that describe the body.
            const QHttpHeaders original = resp.headers();
            const auto ct = original.value(QHttpHeaders::WellKnownHeader::ContentType);
            resp = QHttpServerResponse(QByteArray(ct.data(), ct.size()), compressed, resp.statusCode());
            QHttpHeaders hdrs = resp.headers();
            for (qsizetype n = 0; n < original.size(); ++n) {
                const auto name = original.nameAt(n);
                if (name.compare(QLatin1StringView("content-type"), Qt::CaseInsensitive) == 0
                    || name.compare(QLatin1StringView("content-length"), Qt::CaseInsensitive) == 0)
                    continue;
                hdrs.append(name, original.valueAt(n));
            }
            hdrs.append(QHttpHeaders::WellKnownHeader::ContentEncoding, QStringLiteral("gzip"));
            resp.setHeaders(std::move(hdrs));
        });

    // Bind to TCP or SSL server
    const QHostAddress addr = m_config.listenAddress.isEmpty()
        ? QHostAddress::Any
        : QHostAddress(m_config.listenAddress);

    // Preview-only: no surface the user set a port for, so a taken port (2nd
    // instance) just moves to a free one; the GUI reads the port from the stats.
    const bool previewOnly = !(m_config.webUiEnabled || m_config.restApiEnabled
                               || m_config.mcpEnabled || m_config.arrApiEnabled);

    // A wildcard listen succeeds even if another program holds the port on one
    // local address; requests to that address would then go to it, key included.
    const auto held = heldLocalAddresses(addr, m_config.port);
    if (!held.isEmpty() && !previewOnly) {
        // Status bar too: the server staying off is otherwise only a log line.
        logStatusError(QStringLiteral("WebServer: port %1 is already used by another program on %2 "
                                "— not started").arg(m_config.port).arg(addressListText(held)));
        m_server.reset();
        return false;
    }

    if (m_config.httpsEnabled) {
        auto* sslServer = new QSslServer(m_server.get());
        sslServer->setSslConfiguration(*sslConfig);
        m_tcpServer = sslServer;
    } else {
        m_tcpServer = new QTcpServer(m_server.get());
    }

    // Preview-only: never beside a holder, Windows and macOS would let the listen succeed
    const bool shared = previewOnly
                        && (!held.isEmpty()
                            || (addr == QHostAddress(QHostAddress::Any)
                                && ipv4WildcardHeld(m_config.port, QAbstractSocket::TcpSocket)));
    bool bound = !shared && m_tcpServer->listen(addr, m_config.port);
    if (!bound && previewOnly && m_config.port != 0) {
        logDebug([&]() -> QString { return QStringLiteral("WebServer: preview port %1 taken (%2), using a free one")
                     .arg(argStr(m_config.port),
                          shared ? QStringLiteral("held by another program") : argStr(m_tcpServer->errorString())); });
        bound = m_tcpServer->listen(addr, 0);
    }
    if (!bound) {
        // Status bar too: without the server there is no preview at all
        logStatusError(QStringLiteral("WebServer: failed to listen on port %1: %2")
                     .arg(m_config.port)
                     .arg(m_tcpServer->errorString()));
        m_server.reset();
        m_tcpServer = nullptr;
        return false;
    }
    m_server->bind(m_tcpServer);

    const auto actualPort = m_tcpServer->serverPort();
    logInfo(QStringLiteral("WebServer: listening on %1 port %2%3")
                .arg(argStr(addr == QHostAddress::Any ? QStringLiteral("all interfaces") : addr.toString()),
                     argStr(actualPort),
                     argStr(m_config.httpsEnabled ? QStringLiteral(" (HTTPS)") : QString())));
    // Where the API explains itself. A wildcard bind is shown as localhost.
    const QString base = QStringLiteral("%1://%2:%3")
        .arg(argStr(m_config.httpsEnabled ? QStringLiteral("https") : QStringLiteral("http")),
             argStr(addr == QHostAddress::Any || addr == QHostAddress::AnyIPv4 || addr == QHostAddress::AnyIPv6
                 ? QStringLiteral("localhost")
                 : addr.protocol() == QAbstractSocket::IPv6Protocol
                       ? QStringLiteral("[%1]").arg(addr.toString()) : addr.toString()),
             argStr(actualPort));
    if (m_config.restApiEnabled) {
        logDebug(QStringLiteral("WebServer: REST API playground at %1/api/v1/docs").arg(base));
        logDebug(QStringLiteral("WebServer: OpenAPI document at %1/api/v1/openapi.json").arg(base));
    }
    if (m_config.mcpEnabled) {
        logDebug(QStringLiteral("WebServer: MCP endpoint at %1/mcp%2")
                    .arg(base, m_config.mcpReadOnly ? QStringLiteral(" (read-only tools)")
                                                    : QString()));
    }
    if (m_config.arrApiEnabled) {
        logInfo(QStringLiteral("WebServer: Sonarr/Radarr bridge at %1 (qBittorrent) and %1/torznab "
                               "(Torznab)").arg(base));
    }
    if (!addr.isLoopback()
        && (m_config.webUiEnabled || m_config.restApiEnabled || m_config.mcpEnabled
            || m_config.arrApiEnabled))
        logInfo(QStringLiteral("WebServer: reachable from other hosts; set a listen address "
                               "of 127.0.0.1 to keep it local"));

    emit started(actualPort);
    return true;
}

WebServerConfig WebServerConfig::fromPreferences(const Preferences& prefs)
{
    // The web UI and the REST API are two independent surfaces — either can be
    // enabled without the other.
    WebServerConfig config;
    config.enabled        = true;
    config.port           = prefs.webServerPort();
    config.webUiEnabled   = prefs.webServerEnabled();
    config.restApiEnabled = prefs.webServerRestApiEnabled();
    config.mcpEnabled     = prefs.webServerMcpEnabled();
    config.mcpReadOnly    = prefs.webServerMcpReadOnly();
    config.arrApiEnabled  = prefs.arrApiEnabled();
    config.arrSearchWaitSeconds = prefs.arrSearchWaitSeconds();

    if (config.webUiEnabled || config.restApiEnabled || config.mcpEnabled || config.arrApiEnabled) {
        // Either surface needs the shared server + auth settings: REST authenticates
        // with apiKey, the web UI with a session login.
        config.listenAddress       = prefs.webServerListenAddress();
        config.apiKey              = prefs.webServerApiKey();
        config.gzipEnabled         = prefs.webServerGzipEnabled();
        config.corsAllowedOrigins  = prefs.webServerCorsAllowedOrigins();
        config.templatePath        = prefs.webServerTemplatePath();
        config.sessionTimeout      = prefs.webServerSessionTimeout();
        config.httpsEnabled        = prefs.webServerHttpsEnabled();
        config.certPath            = prefs.webServerCertPath();
        config.keyPath             = prefs.webServerKeyPath();
        config.adminPasswordHash   = prefs.webServerAdminPassword();
        config.adminAllowHiLevFunc = prefs.webServerAdminAllowHiLevFunc();
        config.guestEnabled        = prefs.webServerGuestEnabled();
        config.guestPasswordHash   = prefs.webServerGuestPassword();
    } else {
        // Preview-only: keep it on localhost and expose neither surface.
        config.listenAddress = QStringLiteral("127.0.0.1");
        config.guestEnabled  = false;
    }
    return config;
}

void WebServer::reloadTemplate()
{
    if (m_templateEngine)
        m_templateEngine->reload();
}

void WebServer::stop()
{
    if (!m_server)
        return;

    // Event streams go with the server: their sockets are about to close.
    for (qsizetype i = 0; i < static_cast<qsizetype>(m_eventClients.size()); ++i) {
        if (m_eventHub)
            m_eventHub->removeListener();
    }
    m_eventClients.clear();
    delete m_eventHeartbeat;
    m_eventHeartbeat = nullptr;

    // Same for answers still pending (pool read, byte wait): ~QHttpServerResponder
    // touches its stream, which dies with the server.
    for (const auto& weak : m_pendingResponders)
        if (const PendingResponder pending = weak.lock())
            pending->reset();
    m_pendingResponders.clear();

    m_server.reset();   // Destroys QHttpServer + owned QTcpServer
    m_tcpServer = nullptr;
    m_qbitSessions.clear();
    m_sessionManager.reset();
    m_templateEngine.reset();
    m_streamTokens.clear();

    logInfo(QStringLiteral("WebServer: stopped"));
    emit stopped();
}

bool WebServer::isRunning() const
{
    return m_server != nullptr && m_tcpServer != nullptr && m_tcpServer->isListening();
}

uint16 WebServer::port() const
{
    if (m_tcpServer && m_tcpServer->isListening())
        return m_tcpServer->serverPort();
    return 0;
}

bool WebServer::isHttps() const
{
    return isRunning() && qobject_cast<QSslServer*>(m_tcpServer) != nullptr;
}

QString WebServer::localHost() const
{
    if (!isRunning())
        return {};
    const QHostAddress addr = m_tcpServer->serverAddress();
    // literal, not "localhost": Windows resolves that to ::1 first
    if (addr == QHostAddress::AnyIPv6)
        return QStringLiteral("::1");
    if (addr == QHostAddress::Any || addr == QHostAddress::AnyIPv4)
        return QStringLiteral("127.0.0.1");
    return addr.toString();
}

std::pair<QByteArray, QByteArray> WebServer::issueLoginTicket()
{
    if (!isRunning() || !m_config.webUiEnabled || !m_sessionManager)
        return {};
    const auto t = m_sessionManager->issueTicket(QDateTime::currentMSecsSinceEpoch());
    return {t.id, t.secret};
}

int WebServer::sessionCount() const
{
    return m_sessionManager ? m_sessionManager->activeCount() : 0;
}

// ---------------------------------------------------------------------------
// Dependency injection
// ---------------------------------------------------------------------------

void WebServer::setDownloadQueue(DownloadQueue* dq)  { m_downloadQueue = dq; }
void WebServer::setUploadQueue(UploadQueue* uq)      { m_uploadQueue = uq; }
void WebServer::setServerList(ServerList* sl)         { m_serverList = sl; }
void WebServer::setServerConnect(ServerConnect* sc)   { m_serverConnect = sc; }
void WebServer::setSearchList(SearchList* search)     { m_searchList = search; }
void WebServer::setSharedFileList(SharedFileList* sf) { m_sharedFiles = sf; }
void WebServer::setFriendList(FriendList* fl)         { m_friendList = fl; }
void WebServer::setStatistics(Statistics* stats)      { m_statistics = stats; }
void WebServer::setStatsHistory(StatsHistory* history) { m_statsHistory = history; }
void WebServer::setPreferences(Preferences* prefs)    { m_preferences = prefs; }

// ---------------------------------------------------------------------------
// Route registration
// ---------------------------------------------------------------------------

void WebServer::registerRoutes()
{
    // Body cap — first, so it is tried before every other rule.
    if (auto* cap = m_server->route<BodyCapRule>(QStringLiteral("/.*"),
            QHttpServerRequest::Method::AnyKnown, [](const QHttpServerRequest&) {
                return jsonError(413, QStringLiteral("Request body too large"));
            })) {
        cap->tooLarge = [this](const QHttpServerRequest& req) { return requestBodyTooLarge(req); };
    } else {
        logError(QStringLiteral("WebServer: body size rule not registered"));
    }

    // OPTIONS catch-all for CORS preflight — always registered.
    m_server->route(QStringLiteral("/<arg>"), QHttpServerRequest::Method::Options,
        [](const QUrl&) {
            return QHttpServerResponse(QHttpServerResponse::StatusCode::NoContent);
        });

    // --- Sonarr/Radarr: qBittorrent API + Torznab (own switch) ---
    if (m_config.arrApiEnabled)
        registerArrRoutes();

    // --- Template web interface routes (only if the web UI is enabled) ---
    // Independent of the REST API: the UI is fully server-rendered and does not
    // call /api/v1/*. Gated so "web server disabled" actually serves no UI.
    if (m_config.webUiEnabled) {
        // Login, and every state change of the template pages (POST /)
        m_server->route(QStringLiteral("/"), QHttpServerRequest::Method::Post,
            [this](const QHttpServerRequest& req) {
                return handlePost(req);
            });

        // Main page dispatch (GET /)
        m_server->route(QStringLiteral("/"), QHttpServerRequest::Method::Get,
            [this](const QHttpServerRequest& req) {
                return handlePage(req);
            });

        // App manifest and the header's status poll; before /<arg>, which would take them for assets
        m_server->route(QStringLiteral("/manifest.webmanifest"), QHttpServerRequest::Method::Get,
            [] { return webManifest(); });
        m_server->route(QStringLiteral("/ui/status"), QHttpServerRequest::Method::Get,
            [this](const QHttpServerRequest& req) { return handleUiStatus(req); });
        m_server->route(QStringLiteral("/ui/hello"), QHttpServerRequest::Method::Get,
            [this](const QHttpServerRequest& req) {
                const QUrlQuery q(req.url());
                const QByteArray proof = m_sessionManager
                    ? m_sessionManager->ticketProof(q.queryItemValue(QStringLiteral("id")).toLatin1(),
                                                    q.queryItemValue(QStringLiteral("n")).left(64).toLatin1(),
                                                    QDateTime::currentMSecsSinceEpoch())
                    : QByteArray();
                return proof.isEmpty() ? QHttpServerResponse(QHttpServerResponse::StatusCode::NotFound)
                                       : QHttpServerResponse(QByteArrayLiteral("text/plain"), proof);
            });
        registerBridgeRoutes();
        m_server->route(QStringLiteral("/remotegui/script"), QHttpServerRequest::Method::Get,
            [this](const QHttpServerRequest& req) { return handleRemoteGuiScript(req); });

        // Favicon
        m_server->route(QStringLiteral("/favicon.ico"), QHttpServerRequest::Method::Get,
            [this]() {
                return handleStaticFile(QStringLiteral("favicon.ico"));
            });

        // Static files (images, CSS)
        m_server->route(QStringLiteral("/<arg>"), QHttpServerRequest::Method::Get,
            [this](const QString& file, const QHttpServerRequest& /*req*/) {
                if (file.startsWith(QStringLiteral("api/")))
                    return QHttpServerResponse(QHttpServerResponse::StatusCode::NotFound);
                // Only serve known static file extensions
                if (file.endsWith(QStringLiteral(".gif")) || file.endsWith(QStringLiteral(".jpg")) ||
                    file.endsWith(QStringLiteral(".png")) || file.endsWith(QStringLiteral(".ico")) ||
                    file.endsWith(QStringLiteral(".css")) || file.endsWith(QStringLiteral(".js"))) {
                    return handleStaticFile(file);
                }
                return QHttpServerResponse(QHttpServerResponse::StatusCode::NotFound);
            });

        // The Usenet page talks JSON over its session rather than GET-and-render
        // like the Transfer page, so a reload never repeats an action and a
        // passphrase never lands in a URL.
        m_server->route(QStringLiteral("/usenet/action"), QHttpServerRequest::Method::Post,
            [this](const QHttpServerRequest& req) {
                return handleWebUsenetAction(req);
            });

        m_server->route(QStringLiteral("/usenet/add"), QHttpServerRequest::Method::Post,
            [this](const QHttpServerRequest& req) -> QFuture<QHttpServerResponse> {
                const WebSessionCheck ses = webSession(req);
                const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
                if (!ses.valid)
                    return finishedResponse(jsonError(401, tr("Session expired — log in again")));
                if (!sameOrigin(req))
                    return finishedResponse(jsonError(403, QStringLiteral("Cross-site request refused")));
                if (!ses.admin)
                    return finishedResponse(jsonError(403, tr("Guests cannot add downloads")));
                return handleUsenetAdd(req, /*restApi*/ false);
            });

        m_server->route(QStringLiteral("/usenet/entries"), QHttpServerRequest::Method::Get,
            [this](const QHttpServerRequest& req) {
                return handleWebUsenetEntries(req);
            });

        m_server->route(QStringLiteral("/archive/contents"), QHttpServerRequest::Method::Get,
            [this](const QHttpServerRequest& req) { return handleWebArchive(req); });
    }

    // --- Preview streaming (always available, uses stream token auth) ---
    // Neither web UI nor REST API — the GUI's preview feature relies on it, so it
    // is served regardless of either flag.
    m_server->route(QStringLiteral("/api/v1/downloads/<arg>/preview"), QHttpServerRequest::Method::Get,
        [this](const QString& hash, const QHttpServerRequest& req, QHttpServerResponder& responder) {
            if (!sendPlayerPage(req, responder))
                handlePreviewStream(hash, req, responder);
        });

    // --- Incoming folder browsing (always available, stream-token auth) ---
    // What the GUI opens instead of the file manager when its core runs on
    // another machine. Same gate and same unconditional registration as preview:
    // a remote GUI is exactly the case where both web surfaces may be off.
    m_server->route(QStringLiteral("/api/v1/incoming"), QHttpServerRequest::Method::Get,
        [this](const QHttpServerRequest& req) {
            return handleIncomingListing(req);
        });

    // These answer through the responder rather than by returning a response, as
    // the preview routes do: every QHttpServerResponse holds its body in memory,
    // and these hand over a whole file.
    m_server->route(QStringLiteral("/api/v1/incoming/stream"), QHttpServerRequest::Method::Get,
        [this](const QHttpServerRequest& req, QHttpServerResponder& responder) {
            handleIncomingStream(req, responder);
        });

    m_server->route(QStringLiteral("/api/v1/incoming/download"), QHttpServerRequest::Method::Get,
        [this](const QHttpServerRequest& req, QHttpServerResponder& responder) {
            handleIncomingDownload(req, responder);
        });

    // Usenet preview. A separate route, not a widening of the one above: that
    // one keys on a 32-hex ED2K hash, and a Usenet file is named by an item UUID
    // plus its index within the NZB. It also has to be able to answer "not yet"
    // by waiting, which is why it returns a future.
    m_server->route(QStringLiteral("/api/v1/usenet/<arg>/<arg>/preview"),
        QHttpServerRequest::Method::Get,
        [this](const QString& itemId, const QString& fileIndex, const QHttpServerRequest& req,
               QHttpServerResponder& responder) {
            if (!sendPlayerPage(req, responder))
                handleUsenetPreviewStream(itemId, fileIndex, req, responder);
        });

    // Hoster preview: a hoster item by its id
    m_server->route(QStringLiteral("/api/v1/hoster/<arg>/preview"),
        QHttpServerRequest::Method::Get,
        [this](const QString& id, const QHttpServerRequest& req, QHttpServerResponder& responder) {
            if (!sendPlayerPage(req, responder))
                handleHosterPreviewStream(id, req, responder);
        });

    // Torrent preview: one file of a torrent by its id and file index (-1: the largest playable)
    m_server->route(QStringLiteral("/api/v1/torrents/<arg>/<arg>/preview"),
        QHttpServerRequest::Method::Get,
        [this](const QString& id, const QString& fileIndex, const QHttpServerRequest& req,
               QHttpServerResponder& responder) {
            if (!sendPlayerPage(req, responder))
                handleTorrentPreviewStream(id, fileIndex, req, responder);
        });

    if (m_config.restApiEnabled || m_config.webUiEnabled)
        startEventFeed();

    // --- REST API (/api/v1/*), from the operation table ---
    if (m_config.restApiEnabled) {
        registerApiRoutes();
        registerEventRoute();
        registerDocsRoutes();
    }

    // --- MCP endpoint: its own switch, with or without the REST API ---
    if (m_config.mcpEnabled)
        registerMcpRoute();
}

// ---------------------------------------------------------------------------
// Auth
// ---------------------------------------------------------------------------

WebServer::AuthResult WebServer::checkAuth(const QHttpServerRequest& req)
{
    // No key configured means nobody gets in, not everybody.
    if (m_config.apiKey.isEmpty())
        return {false, jsonError(401, QStringLiteral("Unauthorized: no API key is configured"))};

    // A client that keeps guessing waits; its key is not even looked at.
    const QString client = QStringLiteral("api:") + req.remoteAddress().toString();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_sessionManager) {
        if (const int wait = m_sessionManager->loginWaitSeconds(client, now); wait > 0)
            return {false, tooManyTries(wait, QStringLiteral("Too many wrong API keys; try again later"))};
    }

    const QByteArray key = requestApiKey(req.headers());
    if (key.isEmpty() || !apiKeyMatches(req.headers())) {
        // Only a key that was sent counts as a guess
        if (!key.isEmpty() && m_sessionManager) {
            m_sessionManager->noteLoginFailure(client, now);
            logWarning(QStringLiteral("WebServer: wrong API key from %1").arg(req.remoteAddress().toString()));
        }
        return {false, jsonError(401, QStringLiteral("Unauthorized: invalid or missing API key"))};
    }

    if (m_sessionManager)
        m_sessionManager->noteLoginSuccess(client);
    return {true, QHttpServerResponse(QHttpServerResponse::StatusCode::Ok)};
}

QByteArray WebServer::requestApiKey(const QHttpHeaders& headers)
{
    // X-Api-Key, or the Bearer form MCP clients send
    QByteArray key = headers.combinedValue(QByteArrayLiteral("X-Api-Key"));
    if (key.isEmpty()) {
        const QByteArray bearer = headers.combinedValue(QByteArrayLiteral("Authorization"));
        if (bearer.left(7).toLower() == "bearer ")
            key = bearer.mid(7).trimmed();
    }
    return key;
}

bool WebServer::apiKeyMatches(const QHttpHeaders& headers) const
{
    if (m_config.apiKey.isEmpty())
        return false;
    const QByteArray key = requestApiKey(headers);
    return !key.isEmpty() && constantTimeEquals(key, m_config.apiKey.toUtf8());
}

bool WebServer::requestBodyTooLarge(const QHttpServerRequest& req)
{
    bool ok = false;
    const qint64 declared = req.headers().value(QHttpHeaders::WellKnownHeader::ContentLength)
                                .toLongLong(&ok);
    const qint64 size = std::max(ok ? declared : 0, static_cast<qint64>(req.body().size()));
    if (size <= kAnonBodyCap)
        return false;
    const bool tooLarge = size > kAuthBodyCap
        || !(apiKeyMatches(req.headers()) || webSession(req).valid || hasQBitSession(req));
    if (tooLarge) {
        logDebug([&]() -> QString { return QStringLiteral("WebServer: 413 — %1 byte body from %2 to %3")
                       .arg(size).arg(req.remoteAddress().toString(), req.url().path()); });
    }
    return tooLarge;
}

// ---------------------------------------------------------------------------
// Preview streaming handler
// ---------------------------------------------------------------------------

void WebServer::handlePreviewStream(const QString& hash, const QHttpServerRequest& req,
                                    QHttpServerResponder& responder)
{
    const bool dbg = m_preferences && m_preferences->logWebServer();

    if (dbg) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: GET %1").arg(redactedUrl(req.url())); });
        const auto reqHeaders = req.headers();
        for (qsizetype i = 0; i < reqHeaders.size(); ++i) {
            const QString name = QString::fromLatin1(reqHeaders.nameAt(i));
            logDebug([&]() -> QString { return QStringLiteral("Preview request header: %1: %2")
                .arg(name, isSecretHeader(name) ? QStringLiteral("***")
                                                : QString::fromLatin1(reqHeaders.valueAt(i))); });
        }
    }

    // Authenticate via stream token query parameter
    if (auto refusal = streamTokenRefusal(req, u"Preview")) {
        responder.sendResponse(std::move(*refusal));
        return;
    }

    // "Enable seeking in downloads": a read of an unfinished download waits for
    // its bytes — and has them fetched first — instead of getting the zeros of
    // the preallocated part file. Off: the part file as it is on disk.
    const QByteArray rangeHeader = req.headers().combinedValue(QByteArrayLiteral("Range"));
    const bool seeking = m_preferences && m_preferences->downloadSeeking();
    auto pending = holdResponder(responder);
    auto drop = streamConnection(req);
    const bool browser = drop.browser;

    // ed3k: a 64-hex root names its part file (or the finished file)
    if (hash.size() == 64 && seeking && m_ed3kStreamResolver) {
        auto probe = [this, hash, browser, claim = claimPlayer(hash)](qint64 offset) {
            UsenetStreamSource src = m_ed3kStreamResolver
                ? m_ed3kStreamResolver(hash, offset, steersPlayer(hash, claim.get()))
                : UsenetStreamSource{};
            // no download of it: a whole shared file (upload lists' Preview)
            QString path;
            QString fileName;
            if (!src.found && m_ed3kFileResolver && m_ed3kFileResolver(hash, path, fileName))
                return wholeFileSource(path, fileName);
            passHoles(hash, browser, src);
            return src;
        };
        serveWhenAvailable(std::move(pending), std::move(probe), rangeHeader, kDownloadStreamWaitMs,
                           QStringLiteral("ed3k preview"), std::move(drop));
        return;
    }
    if (hash.size() == 64) {
        auto probe = [this, hash](qint64) {
            QString path;
            QString fileName;
            if (!m_ed3kFileResolver || !m_ed3kFileResolver(hash, path, fileName))
                return UsenetStreamSource{};
            return wholeFileSource(path, fileName);
        };
        serveWhenAvailable(std::move(pending), std::move(probe), rangeHeader, kDownloadStreamWaitMs,
                           QStringLiteral("ed3k preview"), std::move(drop));
        return;
    }

    if (!m_downloadQueue) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: 500 — download queue not available"); });
        (*pending)->sendResponse(jsonError(500, QStringLiteral("Download queue not available")));
        return;
    }

    std::array<uint8, 16> hashBytes{};
    if (hash.size() != 32 || decodeBase16(hash, hashBytes.data(), 16) != 16) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: 400 — invalid hash format: %1").arg(hash); });
        (*pending)->sendResponse(jsonError(400, QStringLiteral("Invalid hash format")));
        return;
    }

    // Seeking on and still downloading: wait for the bytes (PartFile::playFrom).
    // Looked up anew on every poll — the download may finish or go meanwhile.
    if (const auto* download = m_downloadQueue->fileByID(hashBytes.data());
        seeking && download && download->status() != PartFileStatus::Complete) {
        auto probe = [this, hashBytes, hash, browser, claim = claimPlayer(hash)](qint64 offset) {
            PartFile* f = m_downloadQueue ? m_downloadQueue->fileByID(hashBytes.data()) : nullptr;
            if (!f)
                return UsenetStreamSource{};
            UsenetStreamSource src = ed2kStreamSource(*f, offset, steersPlayer(hash, claim.get()));
            passHoles(hash, browser, src);
            return src;
        };
        serveWhenAvailable(std::move(pending), std::move(probe), rangeHeader, kDownloadStreamWaitMs,
                           QStringLiteral("Preview"), std::move(drop));
        return;
    }

    // The hash may name an active download or any other shared file. A finished
    // download leaves the queue — KnownFileList owns it from then on — and a file that
    // came from a shared directory was never in it, so asking the queue alone would
    // answer 404 for nearly everything the Shared Files window can offer to open.
    // Resolved anew on every probe: a download completing mid-stream moves its file.
    auto probe = [this, hashBytes](qint64) {
        QString path;
        QString fileName;
        if (const auto* download = m_downloadQueue ? m_downloadQueue->fileByID(hashBytes.data()) : nullptr) {
            fileName = download->fileName();
            // In progress: fullName() is the .part.met — strip .met for the .part data
            // file. Completed: moved to incoming, filePath() holds the final path.
            if (download->status() == PartFileStatus::Complete && !download->filePath().isEmpty()) {
                path = download->filePath();
            } else {
                path = download->fullName();
                if (path.endsWith(QStringLiteral(".met")))
                    path.chop(4);
            }
        } else if (m_sharedFiles) {
            if (const auto* shared = m_sharedFiles->getFileByID(hashBytes.data())) {
                fileName = shared->fileName();
                path = shared->filePath();
            }
        }
        return wholeFileSource(path, fileName);
    };
    serveWhenAvailable(std::move(pending), std::move(probe), rangeHeader, kDownloadStreamWaitMs,
                       QStringLiteral("Preview"), std::move(drop));
}

void WebServer::handleTorrentPreviewStream(const QString& id, const QString& fileIndexText,
                                           const QHttpServerRequest& req, QHttpServerResponder& responder)
{
    if (auto refusal = streamTokenRefusal(req, u"Torrent preview")) {
        responder.sendResponse(std::move(*refusal));
        return;
    }
    if (!m_btStreamResolver) {
        responder.sendResponse(jsonError(503, QStringLiteral("BitTorrent unavailable")));
        return;
    }
    bool indexOk = false;
    const int fileIndex = fileIndexText.toInt(&indexOk);
    if (!indexOk || fileIndex < -1) {
        responder.sendResponse(jsonError(400, QStringLiteral("Invalid file index")));
        return;
    }

    const QByteArray rangeHeader = req.headers().combinedValue(QByteArrayLiteral("Range"));
    auto resolve = [this, id, fileIndex](bool fetch, qint64 offset) {
        return m_btStreamResolver ? m_btStreamResolver(id, fileIndex, offset, fetch) : UsenetStreamSource{};
    };
    serveDownloadPreview(holdResponder(responder), std::move(resolve),
                         rangeHeader, kDownloadStreamWaitMs, QStringLiteral("Torrent preview"), true,
                         streamConnection(req));
}

void WebServer::handleHosterPreviewStream(const QString& id, const QHttpServerRequest& req,
                                          QHttpServerResponder& responder)
{
    if (auto refusal = streamTokenRefusal(req, u"Hoster preview")) {
        responder.sendResponse(std::move(*refusal));
        return;
    }
    if (!m_hosterStreamResolver) {
        responder.sendResponse(jsonError(503, QStringLiteral("Hoster downloads unavailable")));
        return;
    }
    const QByteArray rangeHeader = req.headers().combinedValue(QByteArrayLiteral("Range"));
    auto resolve = [this, id](bool fetch, qint64 offset) {
        return m_hosterStreamResolver ? m_hosterStreamResolver(id, offset, fetch) : UsenetStreamSource{};
    };
    serveDownloadPreview(holdResponder(responder), std::move(resolve),
                         rangeHeader, kDownloadStreamWaitMs, QStringLiteral("Hoster preview"), true,
                         streamConnection(req));
}

void WebServer::handleUsenetPreviewStream(const QString& itemId, const QString& fileIndexText,
                                          const QHttpServerRequest& req, QHttpServerResponder& responder)
{
    // Same gate as the ED2K route: a stream token, not the REST API key.
    // Preview is served even with both web surfaces switched off, so it cannot
    // lean on either one's authentication.
    if (auto refusal = streamTokenRefusal(req, u"Usenet preview")) {
        responder.sendResponse(std::move(*refusal));
        return;
    }
    const QUrlQuery query(req.query());

    if (!m_usenetStreamResolver) {
        responder.sendResponse(jsonError(503, QStringLiteral("Usenet engine unavailable")));
        return;
    }

    bool indexOk = false;
    const int fileIndex = fileIndexText.toInt(&indexOk);
    if (!indexOk || fileIndex < 0) {
        responder.sendResponse(jsonError(400, QStringLiteral("Invalid file index")));
        return;
    }

    // Which file inside the archive set. Absent means "the first playable one",
    // which is what every URL predating the chooser carries. A malformed value
    // is rejected here rather than passed on: a bad ordinal is a bad request,
    // not a lookup that happens to miss.
    int entryOrdinal = -1;
    if (query.hasQueryItem(QStringLiteral("entry"))) {
        bool entryOk = false;
        entryOrdinal = query.queryItemValue(QStringLiteral("entry")).toInt(&entryOk);
        if (!entryOk || entryOrdinal < 0) {
            responder.sendResponse(jsonError(400, QStringLiteral("Invalid archive entry")));
            return;
        }
    }

    // The request object does not outlive this call, so everything the deferred
    // path needs is copied out now.
    const QByteArray rangeHeader = req.headers().combinedValue(QByteArrayLiteral("Range"));

    // What to ask the queue to fetch at each probe: one chunk from the read offset.
    // The stream probes again as it reads on, so asking for more would promote
    // articles the client is not going to read yet.
    UsenetStreamRequest ask;
    ask.itemId = itemId;
    ask.fileIndex = fileIndex;
    ask.wantLength = kPreviewChunkBytes;
    ask.entryOrdinal = entryOrdinal;

    // Resolving is not a pure lookup (a preview fetches, seeking on or off) — it also tells the queue
    // somebody is watching this item, which is what puts its articles at the
    // front of the schedule. That is why the poll calls it again rather than
    // caching: the boost has to be refreshed for as long as a player is reading.
    auto resolve = [this, ask](bool fetch, qint64 offset) mutable {
        ask.fetch = fetch;
        ask.wantOffset = offset;
        return m_usenetStreamResolver ? m_usenetStreamResolver(ask) : UsenetStreamSource{};
    };
    serveDownloadPreview(holdResponder(responder), std::move(resolve),
                         rangeHeader, kStreamWaitMs, QStringLiteral("Usenet preview"), true,
                         streamConnection(req));
}

WebServer::PendingResponder WebServer::holdResponder(QHttpServerResponder& responder)
{
    std::erase_if(m_pendingResponders, [](const auto& weak) { return weak.expired(); });
    auto pending = std::make_shared<std::unique_ptr<QHttpServerResponder>>(
        std::make_unique<QHttpServerResponder>(std::move(responder)));
    m_pendingResponders.push_back(pending);
    return pending;
}

void WebServer::serveDownloadPreview(PendingResponder responder,
                                     std::function<UsenetStreamSource(bool fetch, qint64 offset)> resolve,
                                     const QByteArray& rangeHeader, int waitMs, const QString& what,
                                     bool alwaysFetch, StreamConnection conn)
{
    const bool seeking = alwaysFetch || (m_preferences && m_preferences->downloadSeeking());
    auto probe = [resolve = std::move(resolve), seeking](qint64 offset) {
        UsenetStreamSource src = resolve(seeking, offset);
        // off: everything mapped counts as there (capped at the file's size);
        // only a source still without pieces waits
        if (!seeking && !src.pieces.isEmpty())
            src.availableEnd = std::numeric_limits<qint64>::max();
        return src;
    };
    serveWhenAvailable(std::move(responder), std::move(probe), rangeHeader, waitMs, what,
                       std::move(conn));
}

void WebServer::serveWhenAvailable(PendingResponder responder,
                                   std::function<UsenetStreamSource(qint64 offset)> probe,
                                   const QByteArray& rangeHeader, int waitMs, const QString& what,
                                   StreamConnection conn)
{
    // Where the answer starts: what has to be there before the file is opened. A suffix
    // range starts nowhere until the size is known; then it waits as any other start.
    const auto range = parseRange(rangeHeader);
    const bool suffix = range && range->suffix >= 0;
    auto start = std::make_shared<qint64>(suffix ? kStreamSizeProbe : range ? range->first : 0);
    auto look = [probe, range, start] {
        UsenetStreamSource src = probe(*start);
        if (*start != kStreamSizeProbe)
            return src;
        const qint64 size = src.found ? sizeOfSource(src) : 0;
        if (size <= 0)
            return src;
        *start = range->startIn(size);
        return probe(*start);
    };

    // Four ways out: the bytes turned up, the file turned out to be unmappable,
    // it went away, or the wait ran out. Only the first is a success, and
    // forgetting the middle two means a removed or solid release holds a player
    // for the whole timeout. A start at or past the end is answered at once
    // too: planRange turns it into the EOF 416 a player probes for.
    // True: answered.
    auto answer = [this, responder, probe, rangeHeader, start, waitMs, what, conn](
                      const UsenetStreamSource& now, bool timedOut) -> bool {
        const qint64 wantStart = *start;
        if (!now.found) {
            logDebug([&]() -> QString { return QStringLiteral("%1: 404 — file gone").arg(what); });
            (*responder)->sendResponse(jsonError(404, QStringLiteral("File not found")));
            return true;
        }
        // A compressed, solid or encrypted archive will never be mappable. Waiting
        // out the poll would end in a 416 that reads like "not yet" — 406 with the
        // reason says "not ever", which is what the user needs to know.
        if (!now.notSeekableReason.isEmpty()) {
            logDebug([&]() -> QString { return QStringLiteral("%1: 406 — %2").arg(what, now.notSeekableReason); });
            (*responder)->sendResponse(jsonError(406, now.notSeekableReason));
            return true;
        }
        // sized from disk (planRange): the size may lag behind on a slow drive
        if (!timedOut && now.pieces.size() == 1 && now.pieces.first().length <= 0 && now.availableEnd > wantStart) {
            const auto onDisk = cachedFileSize(now.pieces.first().path, kSizeFreshMs);
            if (!onDisk || (*onDisk >= 0 && *onDisk <= wantStart && onSlowVolume(now.pieces.first().path)))
                return false;
        }
        const bool pastEnd = now.totalSize > 0 && wantStart >= now.totalSize;
        // Chrome takes the 416 at the end of a wait for the end of the file and stays dead; with
        // the headers sent and the connection dropped it asks again
        const bool headersFirst = conn.browser && now.totalSize > 0 && now.availableEnd > 0 && !now.pieces.isEmpty();
        // a suffix of what an extraction still writes: no end to count from, 416 at once
        const bool noEnd = wantStart == kStreamSizeProbe && now.totalSize <= 0 && now.availableEnd > 0
            && !now.pieces.isEmpty() && now.pieces.first().length > 0;
        if (now.availableEnd > wantStart || pastEnd || headersFirst || noEnd) {
            streamWindow(**responder, now, probe, rangeHeader, waitMs, what, conn);
            return true;
        }
        if (!timedOut)
            return false;
        // The bytes at this offset were asked for and have not come back inside
        // the window — a slow source, or a hole nobody holds. A prompt 416 beats
        // a player hanging on a request that might take the rest of the download.
        logDebug([&]() -> QString { return QStringLiteral("%1: 416 — timed out waiting for byte %2 of \"%3\" (have %4)")
                       .arg(argStr(what), argStr(wantStart), argStr(now.fileName), argStr(now.availableEnd)); });
        (*responder)->sendResponse(rangeNotSatisfiable(now.totalSize > 0 ? now.totalSize : now.availableEnd));
        return true;
    };

    const UsenetStreamSource first = look();
    if (answer(first, false))
        return;

    // Playback has caught up with the write head, or a seek went past it. Hold
    // the request rather than answer it: a zero-byte 206 reads as end-of-stream
    // and every player stops.
    //
    // This runs on the daemon's event loop — the same thread as the downloads —
    // so sleeping here would stall the very transfers being waited for. The
    // responder is held instead and answered from the poll.
    // The server's child: a wait must not outlive stop().
    auto* timer = new QTimer(m_server.get());
    timer->setInterval(kStreamPollMs);
    // A download still gaining bytes renews the wait: a 416 stops the player for good,
    // and a seek's bytes may queue behind what the sources were already asked for
    struct Wait {
        QDeadlineTimer deadline;
        qint64 progress;
    };
    auto wait = std::make_shared<Wait>(Wait{QDeadlineTimer(waitMs), first.progress});

    connect(timer, &QTimer::timeout, this,
            [timer, look = std::move(look), answer = std::move(answer), start, wait, waitMs,
             alive = conn.alive, responder, what] {
        // The player hung up (a seek opens a new request): stop, or this probe keeps
        // asking for the old position for the rest of the wait
        if (alive && !alive()) {
            logDebug([&]() -> QString { return QStringLiteral("%1: player gone while waiting for byte %2")
                           .arg(argStr(what), argStr(*start)); });
            (*responder)->sendResponse(rangeNotSatisfiable(0));
            timer->stop();
            timer->deleteLater();
            return;
        }
        const UsenetStreamSource now = look();
        if (now.progress > wait->progress) {
            wait->progress = now.progress;
            wait->deadline.setRemainingTime(waitMs);
        }
        if (!answer(now, wait->deadline.hasExpired()))
            return;
        timer->stop();
        timer->deleteLater();
    });

    timer->start();
}

void WebServer::streamWindow(QHttpServerResponder& responder, const UsenetStreamSource& now,
                             const std::function<UsenetStreamSource(qint64 offset)>& probe,
                             const QByteArray& rangeHeader, int waitMs, const QString& what,
                             StreamConnection conn)
{
    // a browser may start in a hole (serveWhenAvailable)
    const qint64 startsBefore = conn.browser && now.totalSize > 0 ? now.totalSize : now.availableEnd;
    PreviewWindow w = planRange(now.pieces, now.fileName, now.totalSize, startsBefore, rangeHeader);
    if (w.error) {
        responder.sendResponse(std::move(*w.error));
        return;
    }
    // No total yet (an extraction still writing): no Content-Length can be promised,
    // so one in-memory window with `/*`
    if (w.totalUnknown) {
        sendWindow(responder, std::move(w), now.fileName);
        return;
    }

    // The whole window asked for, streamed as it comes (PreviewStreamDevice). A range-less
    // request gets 200 and the file's size: GStreamer takes Content-Length for the size of
    // the file and never asks again, so a capped 206 played 4 MiB of it (#279).
    UsenetStreamSource first = now;
    first.pieces = w.pieces;
    auto guarded = [self = QPointer<WebServer>(this), probe](qint64 offset) {
        return self ? probe(offset) : UsenetStreamSource{};
    };
    const qint64 length = w.end - w.start + 1;
    auto* device = new PreviewStreamDevice(std::move(guarded), std::move(first), w.start, length,
                                           w.fileSize, waitMs, what, std::move(conn.drop));
    device->open(QIODevice::ReadOnly);

    QHttpHeaders headers;
    headers.append(QHttpHeaders::WellKnownHeader::ContentType, QString::fromUtf8(w.mimeType));
    headers.append(QByteArrayLiteral("Accept-Ranges"), QStringLiteral("bytes"));
    if (w.hasRange) {
        headers.append(QByteArrayLiteral("Content-Range"),
                       QStringLiteral("bytes %1-%2/%3").arg(argStr(w.start), argStr(w.end), argStr(w.fileSize)));
    }
    headers.append(QHttpHeaders::WellKnownHeader::ContentDisposition,
                   contentDisposition(u"inline", now.fileName));

    if (m_preferences && m_preferences->logWebServer())
        logDebug([&]() -> QString { return QStringLiteral("%1: streaming [%2-%3/%4] (on disk to %5)  hasRange=%6")
            .arg(argStr(what), argStr(w.start), argStr(w.end), argStr(w.fileSize), argStr(w.contentEnd),
                 argStr(w.hasRange)); });

    writeDevice(responder, device, headers,
                w.hasRange ? static_cast<QHttpServerResponse::StatusCode>(206)
                           : QHttpServerResponse::StatusCode::Ok);
}

void WebServer::writeDevice(QHttpServerResponder& responder, QIODevice* device,
                            const QHttpHeaders& headers, QHttpServerResponse::StatusCode status)
{
    device->setParent(this);
    const QPointer<QIODevice> sent(device);
    responder.write(device, headers, status);
    // Qt unparents what it takes; a client gone before: not taken, it leaked with its file
    if (sent && sent->parent() == this)
        sent->deleteLater();
}

WebServer::PreviewWindow WebServer::planRange(const QList<UsenetStreamPiece>& piecesIn,
                                              const QString& fileName, qint64 totalSize,
                                              qint64 availableEnd, const QByteArray& rangeHeader) const
{
    const bool dbg = m_preferences && m_preferences->logWebServer();
    PreviewWindow w;

    if (piecesIn.isEmpty()) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: 404 — nothing to serve for %1").arg(fileName); });
        w.error = jsonError(404, QStringLiteral("File not available"));
        return w;
    }

    // A lone piece with no length means "whatever is on disk" — the ED2K route,
    // whose .part file is already preallocated to its final length.
    w.pieces = piecesIn;
    const bool lengthFromDisk = w.pieces.size() == 1 && w.pieces.first().length <= 0;
    if (lengthFromDisk) {
        const qint64 onDisk = cachedFileSize(w.pieces.first().path, kSizeFreshMs).value_or(0);
        w.pieces[0].length = qMax<qint64>(0, onDisk - w.pieces.first().fileOffset);
    }

    // totalSize is what the *finished* file will be, and it is what Content-Range
    // must report: a player derives its duration and seek bar from it, and a
    // total that grows underneath makes both jump.
    w.fileSize = totalSize;
    if (w.fileSize <= 0) {
        w.fileSize = 0;
        for (const UsenetStreamPiece& p : std::as_const(w.pieces))
            w.fileSize += p.length;
    }
    if (w.fileSize <= 0) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: 404 — nothing readable yet: %1")
                       .arg(w.pieces.first().path); });
        w.error = jsonError(404, QStringLiteral("File not available"));
        return w;
    }

    // Pieces of a stated length, and no total: whoever built them knows how far
    // the file goes but not how far it will go — an extraction still writing it
    // out. Its current length is not its length. A lone piece with no length is the
    // opposite case: that length *came* from the preallocated file on disk.
    w.totalUnknown = totalSize <= 0 && !lengthFromDisk;

    // Where the *content* stops. Zero means "the caller does not track holes",
    // which is the ED2K case: its .part file is preallocated and its gaps have
    // always read back as zeros.
    w.contentEnd = availableEnd > 0 ? qMin(availableEnd, w.fileSize) : w.fileSize;

    // Derive MIME type from the original filename
    QMimeDatabase mimeDb;
    w.mimeType = mimeDb.mimeTypeForFile(fileName, QMimeDatabase::MatchExtension).name().toUtf8();

    if (dbg)
        logDebug([&]() -> QString { return QStringLiteral("Preview: file=%1  pieces=%2  size=%3  available=%4  mime=%5")
            .arg(argStr(fileName), argStr(w.pieces.size()), argStr(w.fileSize), argStr(w.contentEnd),
                 QString::fromUtf8(w.mimeType)); });

    // --- Range, for seeking support (required by VLC et al.) ---
    w.start = 0;
    w.end = w.fileSize - 1;
    if (!rangeHeader.isEmpty()) {
        if (dbg)
            logDebug([&]() -> QString { return QStringLiteral("Preview: Range header: %1").arg(QString::fromLatin1(rangeHeader)); });

        const auto range = parseRange(rangeHeader);
        // the end of a file still being written is not where it will end
        if (!range || (range->suffix >= 0 && w.totalUnknown)) {
            logDebug([&]() -> QString { return QStringLiteral("Preview: 416 — unusable Range header: %1")
                .arg(QString::fromLatin1(rangeHeader)); });
            w.error = rangeNotSatisfiable(w.fileSize);
            return w;
        }
        w.start = range->startIn(w.fileSize);
        w.end = range->endIn(w.fileSize);
        // A player probing exactly at the end (VLC after the trailing moov) is
        // ordinary EOF, not worth a warning
        if (w.start == w.fileSize) {
            if (dbg)
                logDebug([&]() -> QString { return QStringLiteral("Preview: 416 — EOF probe at %1").arg(w.fileSize); });
            w.error = rangeNotSatisfiable(w.fileSize);
            return w;
        }
        if (w.start >= w.fileSize || w.start > w.end) {
            logDebug([&]() -> QString { return QStringLiteral("Preview: 416 — out of bounds: start=%1 end=%2 fileSize=%3")
                .arg(argStr(w.start), argStr(w.end), argStr(w.fileSize)); });
            w.error = rangeNotSatisfiable(w.fileSize);
            return w;
        }
        w.hasRange = true;
    } else if (dbg) {
        logDebug(QStringLiteral("Preview: no Range header — serving from byte 0"));
    }

    // Nothing at that offset yet. Whoever called has already waited as long as
    // it was willing to; a zero-byte 206 reads as end-of-stream and stops
    // playback, so say plainly that the range cannot be satisfied instead.
    if (w.start >= w.contentEnd) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: 416 — byte %1 is not downloaded yet (have %2)")
            .arg(argStr(w.start), argStr(w.contentEnd)); });
        w.error = rangeNotSatisfiable(w.fileSize);
    }
    return w;
}

void WebServer::sendWindow(QHttpServerResponder& responder, PreviewWindow w, const QString& fileName)
{
    // Two ceilings, both load-bearing:
    //   - contentEnd, so the preallocated tail of a half-downloaded file is
    //     never handed over as content;
    //   - kPreviewChunkBytes, because the body is assembled in memory.
    // Content-Range states what was actually sent and the client comes back for
    // the next window.
    const qint64 rangeEnd = qMin(qMin(w.end, w.contentEnd - 1), w.start + kPreviewChunkBytes - 1);

    // Usually one piece — but a window landing on a volume boundary spans two
    // files, and stitching them is what makes a RAR set look like one file.
    // Read on the pool, answered back here
    auto pending = holdResponder(responder);
    auto window = std::make_shared<PreviewWindow>(std::move(w));
    QThreadPool::globalInstance()->start([self = QPointer<WebServer>(this), window, fileName, rangeEnd,
                                          pending]() mutable {
        QByteArray data = readPieces(window->pieces, window->start, rangeEnd - window->start + 1);
        // Moved, not copied: the responder must die on the core thread
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, window = std::move(window), fileName,
                                                                 data = std::move(data),
                                                                 pending = std::move(pending)] {
            if (self && *pending)
                (*pending)->sendResponse(self->windowResponse(*window, fileName, data));
        });
    });
}

QHttpServerResponse WebServer::windowResponse(const PreviewWindow& w, const QString& fileName,
                                              const QByteArray& data) const
{
    if (data.isEmpty()) {
        logDebug([&]() -> QString { return QStringLiteral("Preview: 416 — byte %1 could not be read").arg(w.start); });
        return rangeNotSatisfiable(w.fileSize);
    }
    const qint64 rangeEnd = w.start + data.size() - 1;

    // A capped answer to an uncapped request is still a *partial* one, so it has
    // to be 206 with a Content-Range even when the client sent no Range header.
    // Replying 200 would claim the truncated body is the whole file. No total:
    // `/*` rather than a number the player latches onto as the duration.
    const bool partial = w.hasRange || data.size() < w.fileSize || w.totalUnknown;
    const auto statusCode = partial
        ? static_cast<QHttpServerResponse::StatusCode>(206)
        : QHttpServerResponse::StatusCode::Ok;

    QHttpServerResponse resp(w.mimeType, data, statusCode);
    auto headers = resp.headers();
    headers.append(QByteArrayLiteral("Accept-Ranges"), QStringLiteral("bytes"));
    if (partial) {
        headers.append(QByteArrayLiteral("Content-Range"),
                       QStringLiteral("bytes %1-%2/%3")
                           .arg(argStr(w.start), argStr(rangeEnd),
                                w.totalUnknown ? QStringLiteral("*") : QString::number(w.fileSize)));
    }
    headers.append(QHttpHeaders::WellKnownHeader::ContentDisposition,
                   contentDisposition(u"inline", fileName));
    resp.setHeaders(std::move(headers));

    if (m_preferences && m_preferences->logWebServer())
        logDebug([&]() -> QString { return QStringLiteral("Preview: responding %1  body=%2 bytes [%3-%4]")
            .arg(argStr(static_cast<int>(statusCode)), argStr(data.size()), argStr(w.start), argStr(rangeEnd)); });

    return resp;
}

StreamConnection WebServer::streamConnection(const QHttpServerRequest& req)
{
    StreamConnection conn;
    conn.browser = req.headers().combinedValue(QByteArrayLiteral("User-Agent")).contains("Mozilla/");
    // The socket as it is now; none found (another Qt layout): alive stays unknown
    if (m_server) {
        const auto sockets = m_server->findChildren<QTcpSocket*>();
        for (QTcpSocket* s : sockets) {
            if (s->peerPort() == req.remotePort() && s->peerAddress().isEqual(req.remoteAddress())) {
                conn.alive = [sock = QPointer<QTcpSocket>(s)] {
                    return sock && sock->state() == QAbstractSocket::ConnectedState;
                };
                break;
            }
        }
    }
    // Queued: the transfer still has to send what it has. disconnectFromHost, not
    // abort: abort would drop those bytes. No socket found (another Qt layout): the
    // keep-alive timeout closes it.
    conn.drop = [self = QPointer<WebServer>(this), addr = req.remoteAddress(), port = req.remotePort()] {
        if (!self)
            return;
        QMetaObject::invokeMethod(self.data(), [self, addr, port] {
            if (!self || !self->m_server)
                return;
            const auto sockets = self->m_server->findChildren<QTcpSocket*>();
            for (QTcpSocket* s : sockets) {
                if (s->peerPort() == port && s->peerAddress().isEqual(addr)) {
                    s->disconnectFromHost();
                    break;
                }
            }
        }, Qt::QueuedConnection);
    };
    return conn;
}

void WebServer::passHoles(const QString& key, bool browser, UsenetStreamSource& src)
{
    m_idleHoles.apply(key, src, !browser && m_preferences && m_preferences->previewSkipsGaps());
}

std::shared_ptr<const int> WebServer::claimPlayer(const QString& key)
{
    // forget players that are done
    for (auto it = m_playerClaims.begin(); it != m_playerClaims.end();) {
        std::erase_if(it->second, [](const std::weak_ptr<const int>& c) { return c.expired(); });
        it = it->second.empty() ? m_playerClaims.erase(it) : std::next(it);
    }
    auto claim = std::make_shared<const int>(0);
    m_playerClaims[key].push_back(claim);
    return claim;
}

bool WebServer::steersPlayer(const QString& key, const int* claim) const
{
    const auto it = m_playerClaims.find(key);
    if (it == m_playerClaims.end())
        return true;
    // the newest one still running
    for (const auto& weak : std::views::reverse(it->second)) {
        if (const auto c = weak.lock())
            return c.get() == claim;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Incoming folder browsing
// ---------------------------------------------------------------------------

namespace {

/// Containers a browser plays by itself.
///
/// It does not decide *which* link a file gets -- every video and audio file
/// gets the player page, because a link in a page that silently starts a
/// download instead is the worse surprise. It decides whether that page warns
/// and offers the raw URL for VLC, so what the user sees when the black box
/// stays black is an explanation rather than nothing.
bool isBrowserPlayable(const QString& fileName)
{
    static const QStringList kExt = {
        QStringLiteral("mp4"), QStringLiteral("m4v"), QStringLiteral("webm"),
        QStringLiteral("ogv"), QStringLiteral("ogg"), QStringLiteral("mp3"),
        QStringLiteral("m4a"), QStringLiteral("aac"), QStringLiteral("flac"),
        QStringLiteral("wav"),
    };
    return kExt.contains(QFileInfo(fileName).suffix().toLower());
}

/// One link back into these routes, with every value percent-encoded. @p path is relative to
/// /api/v1/, where the pages live, so a reverse proxy may put the server under a folder.
QString incomingHref(const QString& path, const QString& token, const QString& lang,
                     const QString& key, const QString& value)
{
    // encoded by hand: QUrlQuery takes a "%41" in a value as encoded already (a file "100%41.mkv")
    const auto item = [](const QString& k, const QString& v) {
        return k + QLatin1Char('=') + QString::fromLatin1(QUrl::toPercentEncoding(v));
    };
    QStringList items{item(QStringLiteral("token"), token)};
    if (!lang.isEmpty())
        items.append(item(QStringLiteral("lang"), lang));
    if (!value.isEmpty())
        items.append(item(key, value));

    const QString href = path + QLatin1Char('?') + items.join(QLatin1Char('&'));
    return htmlText(href);
}

/// Where a search row comes from: eD2K, or a network a server's catalogue holds.
QString webResultNetwork(const SearchFile& f)
{
    if (!f.isMetaResult())
        return QStringLiteral("eD2K");
    if (f.meta().isNzb())
        return WebServer::tr("Usenet");
    if (f.meta().isTorrent())
        return WebServer::tr("Torrent");
    return WebServer::tr("Web");
}

/// The `filetype_*` sprite suffix for a name — MFC _GetWebImageNameForFileType
/// (srchybrid/WebServer.cpp:4157-4188). Note IMAGE maps to "picture", not
/// "image": that is what the shipped sprite is called.
QString webFileTypeToken(const QString& fileName)
{
    switch (getED2KFileTypeID(fileName)) {
    case ED2KFileType::Audio:           return QStringLiteral("audio");
    case ED2KFileType::Video:           return QStringLiteral("video");
    case ED2KFileType::Image:           return QStringLiteral("picture");
    case ED2KFileType::Program:         return QStringLiteral("program");
    case ED2KFileType::Document:        return QStringLiteral("document");
    case ED2KFileType::Archive:         return QStringLiteral("archive");
    case ED2KFileType::CDImage:         return QStringLiteral("cdimage");
    case ED2KFileType::EmuleCollection: return QStringLiteral("emulecollection");
    default:                            return QStringLiteral("other");
    }
}

/// Video and audio open in the player page (sendPlayerPage), other files as they are.
QString playerArg(const QString& path)
{
    const ED2KFileType type = getED2KFileTypeID(path);
    if (type != ED2KFileType::Video && type != ED2KFileType::Audio)
        return {};
    return QStringLiteral("&player=")
        + QString::fromLatin1(QUrl::toPercentEncoding(path.section(u'/', -1)));
}

/// The `is_*` sprite suffix. Three states, exactly MFC's iComment
/// (srchybrid/WebServer.cpp:1881-1884, 2184-2196): nothing, something to read,
/// or a bad rating — which is rating 1, "Invalid / Corrupt / Fake".
///
/// The blank is is_none, not is_halfnone: the "half" blank is 8px wide because
/// MFC pairs it with the 8px getflc icon in one cell, and using it alone would
/// shift the filename on every row that has no comment.
QString webCommentToken(const AbstractFile& f)
{
    if (f.hasBadRating())
        return QStringLiteral("halfcmtbad");
    if (f.hasComment() || f.hasRating())
        return QStringLiteral("halfcmtgood");
    return QStringLiteral("none");
}

/// The `rating_*` sprite suffix for the container mark: red fake, yellow when
/// only the extension is wrong (MP4 named .avi), blank otherwise.
QString webContainerToken(const ContainerCheck& cc)
{
    switch (cc.mark()) {
    case ContainerMark::Fake:        return QStringLiteral("fake");
    case ContainerMark::Mislabelled: return QStringLiteral("warn");
    case ContainerMark::None:        break;
    }
    return QStringLiteral("none");
}

/// The `rating_*` sprite suffix. MFC's web UI stops at the three-state comment
/// icon above; the GUI shows all six, and so does this.
QString webRatingToken(const AbstractFile& f, bool indicateRatings)
{
    // Same predicate the GUI uses, and the same preference governs it.
    if (!indicateRatings
        || !(f.hasComment() || f.hasRating() || f.isKadCommentSearchRunning())) {
        return QStringLiteral("none");
    }
    const uint32 rating = f.userRating(true);
    if (rating == 6)
        return QStringLiteral("search");
    return QString::number(rating <= 5 ? rating : 0);
}

/// What those two icons mean, for their title=. Same either/or the Qt lists make in
/// fileMarksTooltip(): the rating when there is one, otherwise only that there is
/// something to read. Empty when the row says nothing, so the span stays silent.
QString webRatingTitle(const AbstractFile& f)
{
    const uint32 rating = f.userRating(true);
    if (rating == 6)
        return WebServer::tr("Looking for comments on Kad");
    if (rating >= 1 && rating <= 5)
        return WebServer::tr("Rating: %1").arg(ratingLabel(static_cast<int>(rating)));
    return f.hasComment() ? WebServer::tr("Has comments") : QString{};
}

/// Shared head of both pages. Inline everything: with the web UI disabled there
/// is no stylesheet route to link to. @p extraCss is appended inside the same
/// <style>, which is how the rating sprite sheet gets in (see ratingSpriteCss()).
QString pageHead(const QString& title, const QString& extraCss = {})
{
    return QStringLiteral(
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
        "<title>%1</title><style>"
        "body{font:14px -apple-system,Segoe UI,Roboto,sans-serif;margin:0;padding:24px;"
        "background:#f6f7f9;color:#1c1e21}"
        "h1{font-size:18px;margin:0 0 16px}"
        "a{color:#1268c3;text-decoration:none}a:hover{text-decoration:underline}"
        "table{border-collapse:collapse;width:100%;background:#fff;border:1px solid #dcdfe3;"
        "border-radius:6px;overflow:hidden}"
        "th,td{text-align:left;padding:8px 12px;border-bottom:1px solid #eceef0}"
        "th{background:#f0f2f5;font-weight:600;font-size:12px;text-transform:uppercase;"
        "letter-spacing:.04em;color:#606770}"
        "tr:last-child td{border-bottom:none}"
        "td.n{white-space:nowrap;color:#606770}"
        "td.a{white-space:nowrap}td.a a{margin-right:12px}"
        "video,audio{width:100%;max-width:960px;background:#000;border-radius:6px}"
        "p.empty{color:#606770}"
        "div.warn{max-width:960px;margin:16px 0;padding:12px 14px;background:#fff8e1;"
        "border:1px solid #f0d999;border-radius:6px}"
        "div.warn p{margin:0 0 8px}"
        "div.warn form{display:flex;gap:8px}"
        "div.warn input{flex:1;min-width:0;font:12px ui-monospace,Menlo,Consolas,monospace;"
        "padding:6px 8px;border:1px solid #dcdfe3;border-radius:4px;background:#fff;"
        "color:#1c1e21}"
        "div.warn button{padding:6px 12px;border:1px solid #dcdfe3;border-radius:4px;"
        "background:#f0f2f5;color:#1c1e21;cursor:pointer}"
        // The fallback mark, drawn in CSS: the static asset route only exists while
        // the web UI is enabled, and this page is reachable on a stream token with it
        // off. Used when the sprite sheet cannot be read — see ratingSpriteCss().
        "span.bad{display:inline-block;width:15px;height:15px;line-height:15px;"
        "text-align:center;border-radius:50%;background:#d93025;color:#fff;"
        "font-weight:700;font-size:11px;margin-right:6px;cursor:help}"
        "span.bad.warn{background:#f2b400;color:#1c1e21}"
        "%2</style></head><body>").arg(htmlText(title), extraCss);
}

} // namespace

QFuture<QHttpServerResponse> WebServer::handleIncomingListing(const QHttpServerRequest& req)
{
    auto promise = std::make_shared<QPromise<QHttpServerResponse>>();
    promise->start();
    QFuture<QHttpServerResponse> future = promise->future();

    if (auto refusal = streamTokenRefusal(req, u"Incoming")) {
        promise->addResult(std::move(*refusal));
        promise->finish();
        return future;
    }

    const QUrlQuery query(req.query());
    const QString token = query.queryItemValue(QStringLiteral("token"));
    // ?play= is the same route on purpose: the player page is one <video> tag and
    // a back link, not a surface of its own.
    const QString play = query.queryItemValue(QStringLiteral("play"), QUrl::FullyDecoded);
    const QString rel = query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
    // No session on a token route, so the web UI's pages name their language. Kept
    // only when usable, and handed on to every link the page draws.
    QString lang = query.queryItemValue(QStringLiteral("lang"));
    if (!m_translations || !m_translations->isUsable(lang))
        lang.clear();

    QThreadPool::globalInstance()->start(
        [self = QPointer<WebServer>(this), dirs = incomingDirs(), play, rel, token, lang, promise] {
            IncomingLookup found = lookUpIncoming(dirs, play.isEmpty() ? rel : play, !play.isEmpty());
            QMetaObject::invokeMethod(QCoreApplication::instance(),
                [self, found = std::move(found), play, rel, token, lang, promise] {
                    promise->addResult(self ? self->incomingListingResponse(found, play, rel, token, lang)
                                            : jsonError(503, QStringLiteral("Shutting down")));
                    promise->finish();
                });
        });
    return future;
}

QHttpServerResponse WebServer::incomingListingResponse(const IncomingLookup& found, const QString& play,
                                                       const QString& rel, const QString& token,
                                                       const QString& lang)
{
    const TranslationRouter::Scope language(m_translations, webLanguage({}, lang));

    if (!play.isEmpty()) {
        if (found.abs.isEmpty() || !found.isFile) {
            logDebug([&]() -> QString { return QStringLiteral("Incoming: 404 — cannot play %1").arg(play); });
            return jsonError(404, QStringLiteral("File not found"));
        }
        return QHttpServerResponse(QByteArrayLiteral("text/html; charset=utf-8"),
                                   renderIncomingPlayer(play, QFileInfo(found.abs).fileName(), found.check,
                                                        token, lang));
    }

    if (found.abs.isEmpty()) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 404 — no such folder: %1")
                       .arg(rel.isEmpty() ? QStringLiteral("<incoming>") : rel); });
        return jsonError(404, QStringLiteral("Folder not found"));
    }
    if (!found.isDir) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 400 — not a folder: %1").arg(rel); });
        return jsonError(400, QStringLiteral("Not a folder"));
    }

    return QHttpServerResponse(QByteArrayLiteral("text/html; charset=utf-8"),
                               renderIncomingListing(found, rel, token, lang));
}

WebServer::IncomingLookup WebServer::lookUpIncoming(const IncomingDirs& dirs, const QString& relPath,
                                                    bool wantFile)
{
    IncomingLookup found;
    found.selected = splitIncomingPath(dirs, relPath);
    found.abs = resolveIncomingPath(dirs, relPath);
    if (found.abs.isEmpty())
        return found;

    const QFileInfo info(found.abs);
    found.isDir = info.isDir();
    found.isFile = info.isFile();
    if (wantFile) {
        if (found.isFile)
            found.check = checkFile(found.abs, info.fileName());
        return found;
    }
    if (!found.isDir)
        return found;

    const QString configured = found.selected.usenet ? dirs.usenet
                               : found.selected.categoryIndex > 0
                                   ? dirs.categories.value(found.selected.categoryIndex)
                                   : dirs.global;
    found.spelled = QDir::cleanPath(found.selected.remainder.isEmpty()
                                        ? configured
                                        : configured + QLatin1Char('/') + found.selected.remainder);

    const QFileInfoList entries = QDir(found.abs).entryInfoList(
        QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, QDir::DirsFirst | QDir::Name);
    for (const QFileInfo& fi : entries) {
        IncomingEntry entry{fi.fileName(), fi.canonicalFilePath(), fi.absoluteFilePath(), fi.isDir(),
                            fi.size(), fi.lastModified(), {}};
        // Read for every file: whether the share has settled it is only known back on
        // the core thread, and checkFile() costs nothing for an extension it promises
        // nothing about
        if (!entry.dir)
            entry.check = checkFile(entry.absolute, entry.name);
        found.entries.append(std::move(entry));
    }
    return found;
}

struct WebServer::IncomingSend {
    QString abs;             ///< empty: not a file
    QString name;
    QString suffix;
    QString rel;
    qint64 size = -1;
    ContainerCheck check;    ///< stream only
    bool hasRange = false;
    bool badRange = false;   ///< 416
    qint64 start = 0;
    qint64 end = -1;
    std::shared_ptr<QFile> file;   ///< open at start, no thread affinity; null: could not open
    QByteArray first;              ///< read from it already
};

std::shared_ptr<WebServer::IncomingSend> WebServer::prepareIncomingSend(const IncomingDirs& dirs,
                                                                        const QString& relPath,
                                                                        const QByteArray* rangeHeader)
{
    auto send = std::make_shared<IncomingSend>();
    send->rel = relPath;
    const QString abs = resolveIncomingPath(dirs, relPath);
    const QFileInfo info(abs);
    if (abs.isEmpty() || !info.isFile())
        return send;
    send->abs = abs;
    send->name = info.fileName();
    send->suffix = info.suffix().toLower();
    send->size = info.size();
    if (send->size <= 0)
        return send;
    send->end = send->size - 1;

    if (rangeHeader) {
        send->check = checkFile(abs, send->name);
        send->hasRange = !rangeHeader->isEmpty();
        if (send->hasRange) {
            const auto range = parseRange(*rangeHeader);
            if (!range) {
                send->badRange = true;
                return send;
            }
            send->start = range->startIn(send->size);
            send->end = range->endIn(send->size);
            if (send->start >= send->size || send->start > send->end) {
                send->badRange = true;
                return send;
            }
        }
    }

    auto file = std::make_shared<QFile>(abs);
    if (!openReadShared(*file) || !file->seek(send->start))   // it can still be deleted
        return send;
    const qint64 length = send->end - send->start + 1;
    send->first = file->read(qMin(PrefetchFileDevice::kChunk, length));
    if (send->first.isEmpty())
        return send;
    file->moveToThread(nullptr);   // read on the pool from now on, freed anywhere
    send->file = std::move(file);
    return send;
}

void WebServer::handleIncomingStream(const QHttpServerRequest& req,
                                    QHttpServerResponder& responder)
{
    if (auto refusal = streamTokenRefusal(req, u"Incoming")) {
        responder.sendResponse(std::move(*refusal));
        return;
    }

    const QUrlQuery query(req.query());
    const QString rel = query.queryItemValue(QStringLiteral("file"), QUrl::FullyDecoded);
    const QByteArray rangeHeader = req.headers().combinedValue(QByteArrayLiteral("Range"));

    // Resolve, stat, sniff and open on the pool; answer back here
    auto pending = holdResponder(responder);
    QThreadPool::globalInstance()->start([self = QPointer<WebServer>(this), dirs = incomingDirs(), rel,
                                          rangeHeader, pending]() mutable {
        auto send = prepareIncomingSend(dirs, rel, &rangeHeader);
        // Moved, not copied: the responder must die on the core thread
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, send = std::move(send),
                                                                 pending = std::move(pending)] {
            if (self && *pending)
                self->sendIncomingStream(**pending, *send);
        });
    });
}

void WebServer::sendIncomingStream(QHttpServerResponder& responder, IncomingSend& send)
{
    if (send.size < 0) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 404 — cannot stream %1").arg(send.rel); });
        responder.sendResponse(jsonError(404, QStringLiteral("File not found")));
        return;
    }
    if (send.size == 0) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 404 — nothing to stream in %1").arg(send.rel); });
        responder.sendResponse(jsonError(404, QStringLiteral("File not available")));
        return;
    }

    // Deliberately not sendWindow(). That one assembles its body in memory,
    // because a preview is stitched out of a release that is still arriving, and
    // its 4 MiB cap makes every answer a 206 — including the answer to a request
    // that carried no Range at all, which a browser then saves as a truncated
    // download. A finished file is one contiguous file on disk with no holes, so
    // it streams straight off the device and a range-less GET gets its 200.
    if (send.badRange) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 416 — bad Range for %1 (size %2)").arg(send.rel).arg(send.size); });
        responder.sendResponse(rangeNotSatisfiable(send.size));
        return;
    }
    if (!send.file) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 500 — cannot open %1").arg(send.abs); });
        responder.sendResponse(jsonError(500, QStringLiteral("Cannot open file")));
        return;
    }

    // Parented rather than owned outright, same as the download route: the
    // responder documents that it takes the device, and a parent makes the other
    // reading harmless instead of a leak per request.
    auto* device = new PrefetchFileDevice(std::move(send.file), send.end - send.start + 1,
                                          std::move(send.first), *QThreadPool::globalInstance(), this);
    device->open(QIODevice::ReadOnly);

    const QString& name = send.name;
    const ContainerCheck& real = send.check;
    QMimeDatabase mimeDb;

    // The extension decides the type, not the content: QMimeDatabase content
    // matching demotes every real .mp4 to video/quicktime, which some browsers
    // then refuse to play. The one exception is a file whose magic positively
    // contradicts its name -- an incoming folder is full of those, and sending
    // the type it really is turns a player stuck at 0:00 into one that plays.
    QString mimeName = mimeDb.mimeTypeForFile(name, QMimeDatabase::MatchExtension).name();
    if (real.isSuspect()) {
        // Only a container we positively identified may change the type. Knowing
        // the file is not what it claims is not the same as knowing what it is,
        // and guessing there would just trade one wrong type for another.
        logDebug([&]() -> QString { return QStringLiteral("Incoming: %1 is named .%2 but contains %3")
                       .arg(name, send.suffix,
                            real.actual.isEmpty() ? QStringLiteral("no recognised container")
                                                  : real.actual); });
        if (!real.mimeType.isEmpty())
            mimeName = real.mimeType;
    }

    const auto isActiveWebType = [](const QString& mime) {
        const QString lower = mime.toLower();
        return lower == QLatin1StringView("text/html")
            || lower == QLatin1StringView("application/xhtml+xml")
            || lower == QLatin1StringView("image/svg+xml")
            || lower == QLatin1StringView("text/xml")
            || lower == QLatin1StringView("application/xml")
            || lower == QLatin1StringView("application/javascript")
            || lower == QLatin1StringView("text/javascript")
            || lower == QLatin1StringView("application/x-javascript")
            || lower.endsWith(QLatin1StringView("+xml"));
    };
    const bool forceAttachment = isActiveWebType(mimeName);
    if (forceAttachment)
        mimeName = QStringLiteral("application/octet-stream");

    QHttpHeaders headers;
    headers.append(QHttpHeaders::WellKnownHeader::ContentType, mimeName);
    headers.append(
        QByteArrayLiteral("Content-Security-Policy"),
        forceAttachment
            ? QStringLiteral("sandbox")
            : QStringLiteral("default-src 'none'; media-src 'self'; img-src 'self'; "
                             "object-src 'self'; style-src 'unsafe-inline'; "
                             "base-uri 'none'; form-action 'none'; frame-ancestors 'none'"));
    headers.append(QByteArrayLiteral("X-Content-Type-Options"), QStringLiteral("nosniff"));
    // Unlike the download route this one keeps the promise, so it may make it.
    headers.append(QByteArrayLiteral("Accept-Ranges"), QStringLiteral("bytes"));
    if (send.hasRange) {
        headers.append(QByteArrayLiteral("Content-Range"),
                       QStringLiteral("bytes %1-%2/%3").arg(send.start).arg(send.end).arg(send.size));
    }
    // inline for safe media playback, attachment for active web content to prevent stored XSS.
    headers.append(QHttpHeaders::WellKnownHeader::ContentDisposition,
                   contentDisposition(forceAttachment ? u"attachment" : u"inline", name));

    writeDevice(responder, device, headers,
                send.hasRange ? static_cast<QHttpServerResponse::StatusCode>(206)
                              : QHttpServerResponse::StatusCode::Ok);
}

void WebServer::handleIncomingDownload(const QHttpServerRequest& req,
                                       QHttpServerResponder& responder)
{
    if (auto refusal = streamTokenRefusal(req, u"Incoming")) {
        responder.sendResponse(std::move(*refusal));
        return;
    }

    const QUrlQuery query(req.query());
    const QString rel = query.queryItemValue(QStringLiteral("file"), QUrl::FullyDecoded);

    // Resolve, stat and open on the pool; answer back here
    auto pending = holdResponder(responder);
    QThreadPool::globalInstance()->start([self = QPointer<WebServer>(this), dirs = incomingDirs(), rel, pending]() mutable {
        auto send = prepareIncomingSend(dirs, rel, nullptr);
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, send = std::move(send),
                                                                 pending = std::move(pending)] {
            if (self && *pending)
                self->sendIncomingDownload(**pending, *send);
        });
    });
}

void WebServer::sendIncomingDownload(QHttpServerResponder& responder, IncomingSend& send)
{
    if (send.abs.isEmpty()) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 404 — cannot download %1").arg(send.rel); });
        responder.sendResponse(jsonError(404, QStringLiteral("File not found")));
        return;
    }
    const QString& name = send.name;
    QMimeDatabase mimeDb;
    QHttpHeaders headers;
    headers.append(QHttpHeaders::WellKnownHeader::ContentType,
                   mimeDb.mimeTypeForFile(name, QMimeDatabase::MatchExtension).name());
    // Deliberately no Accept-Ranges: this route always answers with the whole
    // file, so advertising resumability would be a promise it does not keep. A
    // client that wants ranges has /api/v1/incoming/stream.
    headers.append(QHttpHeaders::WellKnownHeader::ContentDisposition,
                   contentDisposition(u"attachment", name));

    if (send.size == 0) {
        responder.write(QByteArray(), headers, QHttpServerResponse::StatusCode::Ok);
        return;
    }
    if (!send.file) {
        logDebug([&]() -> QString { return QStringLiteral("Incoming: 500 — cannot open %1").arg(send.abs); });
        responder.sendResponse(jsonError(500, QStringLiteral("Cannot open file")));
        return;
    }

    // Parented rather than owned outright: the responder documents that it takes
    // the device, and a parent makes the other reading harmless instead of a leak
    // per download.
    auto* device = new PrefetchFileDevice(std::move(send.file), send.size, std::move(send.first), *QThreadPool::globalInstance(), this);
    device->open(QIODevice::ReadOnly);
    writeDevice(responder, device, headers, QHttpServerResponse::StatusCode::Ok);
}

bool WebServer::streamTokenValid(const QHttpServerRequest& req)
{
    const QUrlQuery query(req.query());
    return m_streamTokens.check(query.queryItemValue(QStringLiteral("token"))).has_value();
}

std::optional<QHttpServerResponse> WebServer::streamTokenRefusal(const QHttpServerRequest& req,
                                                                 QStringView what)
{
    const QString address = req.remoteAddress().toString();
    const QString client = QStringLiteral("stream:") + address;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    // While backing off the token is not even looked at.
    if (m_sessionManager) {
        if (const int wait = m_sessionManager->loginWaitSeconds(client, now, kFreeStreamTokenTries);
            wait > 0) {
            static LogRepeatGate gate;   // each retry while backing off: one line a minute
            if (const QString line = gate.filter(address, QStringLiteral("%1: 429 — too many wrong stream tokens from %2").arg(what, address));
                !line.isEmpty())
                logWarning(line);
            return tooManyTries(wait, QStringLiteral("Too many wrong stream tokens; try again later"));
        }
    }

    if (streamTokenValid(req)) {
        if (m_sessionManager)
            m_sessionManager->noteLoginSuccess(client);
        return std::nullopt;
    }

    // Only a token that was sent counts as a guess
    const bool sent = !QUrlQuery(req.query()).queryItemValue(QStringLiteral("token")).isEmpty();
    if (sent && m_sessionManager)
        m_sessionManager->noteLoginFailure(client, now);
    logDebug([&]() -> QString { return QStringLiteral("%1: 401 — invalid or missing stream token").arg(what); });
    return jsonError(401, QStringLiteral("Invalid or missing stream token"));
}

bool WebServer::sendPlayerPage(const QHttpServerRequest& req, QHttpServerResponder& responder)
{
    // VLC and the page's own <video> do not ask for HTML
    const QUrlQuery query(req.query());
    if (!m_config.webUiEnabled || !query.hasQueryItem(QStringLiteral("player"))
        || !req.headers().combinedValue(QByteArrayLiteral("Accept")).contains("text/html"))
        return false;
    // a custom template may lack it
    const QString page = m_templateEngine ? m_templateEngine->section(QStringLiteral("PLAYER")) : QString();
    if (page.isEmpty())
        return false;
    if (auto refusal = streamTokenRefusal(req, u"Player")) {
        responder.sendResponse(std::move(*refusal));
        return true;
    }

    const QString lang = webLanguage(webSession(req).id);
    const TranslationRouter::Scope language(m_translations, lang);
    const QString name = query.queryItemValue(QStringLiteral("player"), QUrl::FullyDecoded);
    QHttpServerResponse resp(QByteArrayLiteral("text/html; charset=utf-8"),
        WebTemplateEngine::substitute(page, {
            {QStringLiteral("HtmlLang"), htmlText(htmlLangCode(lang))},
            {QStringLiteral("PlayerTitle"), htmlText(name.isEmpty() ? tr("Preview") : name)}}).toUtf8());
    QHttpHeaders hdrs = resp.headers();
    hdrs.append(QHttpHeaders::WellKnownHeader::CacheControl, QByteArrayLiteral("no-store"));
    hdrs.append(QByteArrayLiteral("Content-Security-Policy"),
                QByteArrayLiteral("default-src 'none'; media-src 'self'; connect-src 'self'; img-src 'self'; "
                                  "style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
                                  "base-uri 'none'; form-action 'none'; frame-ancestors 'none'"));
    resp.setHeaders(std::move(hdrs));
    responder.sendResponse(std::move(resp));
    return true;
}

WebServer::IncomingDirs WebServer::incomingDirs() const
{
    IncomingDirs dirs;
    if (!m_preferences)
        return dirs;
    dirs.global = m_preferences->incomingDir();
    dirs.config = m_preferences->configDir();
    const auto categories = m_preferences->categories();
    for (int i = 1; i < categories.size(); ++i) {
        // Only a category with a folder of its own is addressable as "!N". One that
        // falls back to the global dir is already reachable at the plain root, and
        // giving it a second address would let the same file appear twice.
        if (!categories.at(i).incomingPath.isEmpty())
            dirs.categories.insert(i, m_preferences->incomingDirForCategory(i));
    }
    if (const QString un = m_preferences->usenetDownloadDir();
        !un.isEmpty() && !samePath(un, dirs.global))
        dirs.usenet = un;
    return dirs;
}

WebServer::IncomingRoot WebServer::splitIncomingPath(const IncomingDirs& dirs, const QString& relPath)
{
    // Windows clients send backslashes; normalise before anything is inspected,
    // or "..\\.." walks straight past the component check in the caller.
    QString rel = relPath;
    rel.replace(QLatin1Char('\\'), QLatin1Char('/'));

    if (!rel.startsWith(QLatin1Char('!')))
        return {dirs.global.isEmpty() ? QString{} : QFileInfo(dirs.global).canonicalFilePath(), rel, -1};

    const qsizetype cut = rel.indexOf(QLatin1Char('/'));
    const QStringView token = cut < 0 ? QStringView{rel}.mid(1)
                                      : QStringView{rel}.mid(1, cut - 1);
    if (token == u"u") {
        if (dirs.usenet.isEmpty())
            return {};
        return {QFileInfo(dirs.usenet).canonicalFilePath(),
                cut < 0 ? QString{} : rel.mid(cut + 1), -1, true};
    }
    bool ok = false;
    const int index = token.toInt(&ok);
    if (!ok || index <= 0 || !dirs.categories.contains(index))
        return {};

    return {QFileInfo(dirs.categories.value(index)).canonicalFilePath(),
            cut < 0 ? QString{} : rel.mid(cut + 1), index};
}

QString WebServer::resolveIncomingPath(const IncomingDirs& dirs, const QString& relPath)
{
    const IncomingRoot selected = splitIncomingPath(dirs, relPath);
    const QString root = selected.root;
    if (root.isEmpty())
        return {};
    // keys, tokens and passwords; with --config incoming itself may sit in the config folder
    const auto isConfig = [&](const QString& path) {
        return holdsAppSecrets(dirs.config, path)
            || (atOrBelowOnDisk(dirs.config, path)
                && (sameOnDisk(dirs.config, root) || !atOrBelowOnDisk(dirs.config, root)));
    };
    if (selected.remainder.isEmpty())
        return isConfig(root) ? QString{} : root;

    const QString rel = selected.remainder;
    if (QDir::isAbsolutePath(rel))
        return {};

    // Component-wise, not a substring search: a release directory may legitimately
    // contain ".." inside a name.
    const QStringList parts = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        if (part == QLatin1String(".."))
            return {};
    }

    // canonicalFilePath resolves symlinks, so a link inside the folder that points
    // outside it fails the containment test rather than passing it. It is also
    // empty for anything that does not exist, which is the 404 the callers want.
    const QString abs = QFileInfo(root + QLatin1Char('/') + parts.join(QLatin1Char('/')))
                            .canonicalFilePath();
    if (abs.isEmpty())
        return {};
    if (abs != root && !abs.startsWith(root + QLatin1Char('/')))
        return {};

    return isConfig(abs) ? QString{} : abs;
}

QString WebServer::resolveWebAsset(const QString& fileName) const
{
    // One segment, always: the /<arg> route captures [^/]+ and the favicon route
    // passes a literal. A separator here is malformed, not merely suspicious, so
    // this rejects outright rather than walking components the way the sibling
    // resolveIncomingPath() has to.
    if (fileName.isEmpty()
        || fileName.contains(QLatin1Char('/')) || fileName.contains(QLatin1Char('\\'))
        || fileName == QLatin1String(".") || fileName == QLatin1String(".."))
        return {};

    // Template dir first so a theme can override any single file, then the user's
    // overrides, the shipped assets last so either only has to hold what it changes.
    for (const QString& root : {m_webAssetOverrideDir, m_webDataDir, m_webBundleDir}) {
        if (root.isEmpty())
            continue;
        // Canonicalised per request, not once in start(): config/webserver/ may not
        // exist yet when start() runs (seeding is a separate pass) and
        // canonicalFilePath() is empty for a missing path, so caching that would
        // disable asset serving for the life of the process. Two extra stats per
        // hit, against responses already carrying Cache-Control: max-age=3600.
        const QString base = QFileInfo(root).canonicalFilePath();
        if (base.isEmpty())
            continue;
        // Resolves symlinks, so a link in a theme dir pointing out of it fails
        // containment instead of passing it. Empty for anything missing -- which is
        // exactly the per-file fall-through to the next root.
        const QString abs = QFileInfo(base + QLatin1Char('/') + fileName).canonicalFilePath();
        if (abs.isEmpty() || !abs.startsWith(base + QLatin1Char('/')))
            continue;
        return abs;
    }
    return {};
}

QString WebServer::ratingSpriteCss() const
{
    if (m_ratingSpriteCss)
        return *m_ratingSpriteCss;

    // Carry the sheet rather than link it: the static asset route only exists while
    // the web UI is on, and this page is reachable on a stream token with it off.
    // At 410 bytes that is cheaper than the request it saves, and it keeps the marks
    // pixel-identical to the ones the web UI and the Qt lists draw.
    // Same two-tier resolution as the static route: a theme shipping its own
    // sprite-rating.png gets its marks inlined here too. Empty path -> open() fails.
    QFile sheet(resolveWebAsset(QStringLiteral("sprite-rating.png")));
    if (!sheet.open(QIODevice::ReadOnly)) {
        m_ratingSpriteCss.emplace();
        return *m_ratingSpriteCss;
    }

    // Cell order and offsets are generate_sprites.py's, the same ones
    // config/webserver/sprite-rating.css uses: none, 0-5, search, fake, warn.
    QString css = QStringLiteral(
        ".rm{display:inline-block;width:16px;height:16px;vertical-align:middle;"
        "background-image:url(data:image/png;base64,%1)}")
        .arg(QString::fromLatin1(sheet.readAll().toBase64()));
    for (int cell = 0; cell < 10; ++cell) {
        css += QStringLiteral(".rm%1{background-position:-%2px 0}")
                   .arg(cell).arg(cell * 16);
    }

    m_ratingSpriteCss = css;
    return *m_ratingSpriteCss;
}

QByteArray WebServer::renderIncomingListing(const IncomingLookup& found, const QString& relPath,
                                            const QString& token, const QString& lang) const
{
    // A category root is addressed as "!N/...", which is an implementation
    // detail the breadcrumb should not show — name the category instead.
    const IncomingRoot& selected = found.selected;
    const QList<IncomingEntry>& entries = found.entries;
    const QString rootLabel =
        selected.usenet ? tr("Incoming") + QLatin1Char('/') + tr("Usenet")
        : selected.categoryIndex > 0 && m_preferences
            ? tr("Incoming") + QLatin1Char('/') + m_preferences->category(selected.categoryIndex).title
            : tr("Incoming");
    const QString here = selected.remainder.isEmpty()
                             ? rootLabel
                             : rootLabel + QLatin1Char('/') + selected.remainder;
    const QString spriteCss = ratingSpriteCss();
    QString html = pageHead(here, spriteCss);

    html += QStringLiteral("<h1>%1</h1>").arg(htmlText(here));

    // Every category with a folder of its own shows at the top level as a
    // directory. They are not *inside* the global incoming folder, so nothing
    // relative could reach them — the "!N" address is what makes them
    // browsable at all.
    QList<QPair<QString, QString>> categoryRoots;   // address, name
    if (relPath.isEmpty() && m_preferences) {
        if (const QString un = m_preferences->usenetDownloadDir();
            !un.isEmpty() && !samePath(un, m_preferences->incomingDir()))
            categoryRoots.append({QStringLiteral("!u"), tr("Usenet")});
        const auto categories = m_preferences->categories();
        for (int i = 1; i < categories.size(); ++i) {
            if (!categories.at(i).incomingPath.isEmpty())
                categoryRoots.append({QStringLiteral("!%1").arg(i), categories.at(i).displayName()});
        }
    }

    if (entries.isEmpty() && categoryRoots.isEmpty() && relPath.isEmpty()) {
        html += QStringLiteral("<p class=\"empty\">%1</p>")
                    .arg(htmlText(tr("Nothing has finished downloading yet.")));
        html += QStringLiteral("</body></html>");
        return html.toUtf8();
    }

    // One pass over the share, not one lookup per entry: forEachFile() holds the map
    // lock for its duration, and a finished-downloads folder can hold thousands of
    // files. Same trick, for the same reason, as handleBrowseDirectory().
    //
    // Matched by folder spelling, no syscall here: the share stores the path as
    // configured, the listing's folder is canonical, and on macOS a temp or symlinked
    // folder is /var in one and /private/var in the other. The pool hands back both.
    QSet<QString> namesHere;
    for (const IncomingEntry& entry : entries) {
        if (!entry.dir)
            namesHere.insert(entry.name.toLower());
    }
    const QSet<QString> dirSpellings{QDir::cleanPath(found.abs).toLower(), found.spelled.toLower()};
    QHash<QString, KnownFile*> sharedByName;
    if (m_sharedFiles && !namesHere.isEmpty()) {
        m_sharedFiles->forEachFile([&](KnownFile* file) {
            if (!file || file->filePath().isEmpty()
                || !namesHere.contains(file->fileName().toLower()))
                return;
            const QString path = QDir::cleanPath(file->filePath());
            if (dirSpellings.contains(path.section(QLatin1Char('/'), 0, -2).toLower()))
                sharedByName.insert(path.section(QLatin1Char('/'), -1).toLower(), file);
        });
    }

    html += QStringLiteral("<table><tr><th>%1</th><th>%2</th><th>%3</th><th></th></tr>")
                .arg(htmlText(tr("Name")), htmlText(tr("Size")), htmlText(tr("Modified")));

    for (const auto& [address, title] : categoryRoots) {
        html += QStringLiteral("<tr><td><a href=\"%1\">%2/</a></td><td class=\"n\"></td>"
                               "<td class=\"n\"></td><td class=\"a\"></td></tr>")
                    .arg(incomingHref(QStringLiteral("incoming"), token, lang,
                                      QStringLiteral("path"), address),
                         htmlText(title));
    }

    if (!relPath.isEmpty()) {
        // From "!1" this yields "", i.e. the virtual root that lists the
        // category folders — which is where the user came from.
        const qsizetype cut = relPath.lastIndexOf(QLatin1Char('/'));
        const QString up = cut < 0 ? QString{} : relPath.left(cut);
        html += QStringLiteral("<tr><td><a href=\"%1\">../</a></td><td></td><td></td>"
                               "<td></td></tr>")
                    .arg(incomingHref(QStringLiteral("incoming"), token, lang,
                                      QStringLiteral("path"), up));
    }

    for (const IncomingEntry& entry : entries) {
        const QString& name = entry.name;
        const QString rel = relPath.isEmpty() ? name
                                              : relPath + QLatin1Char('/') + name;
        const QString modified = htmlText(webDateTime(entry.modified, {}, lang));

        if (entry.dir) {
            html += QStringLiteral("<tr><td><a href=\"%1\">%2/</a></td><td class=\"n\"></td>"
                                   "<td class=\"n\">%3</td><td class=\"a\"></td></tr>")
                        .arg(incomingHref(QStringLiteral("incoming"), token, lang,
                                          QStringLiteral("path"), rel),
                             htmlText(name), modified);
            continue;
        }

        QString actions = QStringLiteral("<a href=\"%1\">%2</a>")
                              .arg(incomingHref(QStringLiteral("incoming/download"), token, lang,
                                                QStringLiteral("file"), rel),
                                   htmlText(tr("Download")));

        // Video and audio get a second link, and it is always the player page --
        // never the raw stream URL. Whether the browser can decode the container
        // is a question the player page answers; a link here that turns into a
        // download the moment it is clicked is not a link the listing should
        // offer at all.
        const ED2KFileType type = getED2KFileTypeID(name);
        const bool media = type == ED2KFileType::Video || type == ED2KFileType::Audio;
        if (media) {
            actions += QStringLiteral("<a href=\"%1\">%2</a>")
                           .arg(incomingHref(QStringLiteral("incoming"), token, lang,
                                             QStringLiteral("play"), rel),
                                htmlText(tr("Play")));
        }

        // Say it here rather than only on the player page. Finding out that a file is
        // not what it claims after clicking Play and watching a black rectangle is how
        // this got reported in the first place. No file-type gate: checkFile() already
        // answers Unchecked for every extension we promise nothing about, and gating
        // again only made this list narrower than the other three.
        //
        // Prefer the shared file's own verdict where there is one — the daemon's sweep
        // has usually settled it already, and it is the same answer either way.
        const KnownFile* known = sharedByName.value(name.toLower(), nullptr);
        ContainerCheck check;
        if (known)
            check = known->containerCheckIfResolved();
        // Nothing has settled it yet: the pool's read (lookUpIncoming)
        if (check.verdict == ContainerVerdict::Unchecked)
            check = entry.check;
        QString marker;
        if (check.isSuspect()) {
            const QString why = htmlText(containerWarningText(check, name));
            const bool mild = check.isMislabelled();
            marker = spriteCss.isEmpty()
                         // No sheet: fall back to the mark drawn in the page's own CSS.
                         ? QStringLiteral("<span class=\"%1\" title=\"%2\">!</span>")
                               .arg(mild ? QStringLiteral("bad warn") : QStringLiteral("bad"), why)
                         : QStringLiteral("<span class=\"rm %1\" title=\"%2\"></span>")
                               .arg(mild ? QStringLiteral("rm9") : QStringLiteral("rm8"), why);
        }

        // And what other users said, for the files the share knows — the same rating
        // mark, from the same sheet, as the Qt lists and the web UI draw.
        QString rating;
        if (known && !spriteCss.isEmpty()) {
            const QString cell = webRatingToken(*known, m_preferences
                                                        && m_preferences->indicateRatings());
            if (cell != QLatin1String("none")) {
                rating = QStringLiteral("<span class=\"rm rm%1\" title=\"%2\"></span>")
                             .arg(cell == QLatin1String("search")
                                      ? QStringLiteral("7") : QString::number(cell.toInt() + 1),
                                  htmlText(webRatingTitle(*known)));
            }
        }

        html += QStringLiteral("<tr><td>%1%2%3</td><td class=\"n\">%4</td><td class=\"n\">%5</td>"
                               "<td class=\"a\">%6</td></tr>")
                    .arg(marker, rating, htmlText(name), formatByteSize(entry.size), modified,
                         actions);
    }

    html += QStringLiteral("</table></body></html>");
    return html.toUtf8();
}

QByteArray WebServer::renderIncomingPlayer(const QString& relPath, const QString& fileName,
                                           const ContainerCheck& real,
                                           const QString& token, const QString& lang) const
{
    const qsizetype cut = relPath.lastIndexOf(QLatin1Char('/'));
    const QString folder = cut < 0 ? QString{} : relPath.left(cut);
    const QString src = incomingHref(QStringLiteral("incoming/stream"), token, lang,
                                     QStringLiteral("file"), relPath);
    // A file whose magic contradicts its name decides its own element -- the fake
    // .wmv that prompted this is an MP3, and a <video> tag can only ever show a
    // black rectangle for it.
    const QString realMime = real.mimeType;
    const bool audio = realMime.isEmpty()
                           ? getED2KFileTypeID(fileName) == ED2KFileType::Audio
                           : realMime.startsWith(QLatin1String("audio/"));

    QString html = pageHead(fileName);
    html += QStringLiteral("<h1><a href=\"%1\">&larr;</a> %2</h1>")
                .arg(incomingHref(QStringLiteral("incoming"), token, lang,
                                  QStringLiteral("path"), folder),
                     htmlText(fileName));
    html += QStringLiteral("<%1 controls autoplay src=\"%2\"></%1>")
                .arg(audio ? QStringLiteral("audio") : QStringLiteral("video"), src);

    // The element above is offered either way -- browsers differ, and one that
    // does decode this container should not be talked out of it. The notice
    // below says why it might stay black, and the two reasons are worth telling
    // apart: a container the browser has no decoder for is fixed by opening VLC,
    // a file whose bytes are not what its name claims is fixed by nothing, and
    // sending someone to VLC for that one just wastes their time twice.
    const QString ext = QFileInfo(fileName).suffix().toLower();
    // The sentences are translated and escaped whole; the markup goes in as arguments.
    const auto strong = [](const QString& text) {
        return QStringLiteral("<strong>%1</strong>").arg(htmlText(text));
    };
    QString notice;
    QString callToAction = htmlText(tr("Open this URL in VLC or another player:"));
    if (real.verdict == ContainerVerdict::WrongContainer) {
        notice = htmlText(tr("This file is named %1 but its contents are %2. The name is wrong "
                             "— common for files off the ed2k network — so a player that "
                             "trusts it finds no %3 and sits at 0:00. It is being served as "
                             "its real type, so it may still play above."))
                     .arg(strong(QLatin1Char('.') + ext), strong(real.actual),
                          htmlText(real.expected));
    } else if (real.verdict == ContainerVerdict::NoKnownContainer) {
        // The signature its extension requires is missing and nothing else
        // matches, which is what a fake usually looks like from here. Say that
        // plainly: pointing this one at VLC only wastes the trip twice.
        notice = htmlText(tr("This file is named %1 but does not start with the %2 signature "
                             "every one of them has, and its contents match no media container "
                             "we recognise. It is very likely a fake or a corrupt download — no "
                             "player will get anything out of it."))
                     .arg(strong(QLatin1Char('.') + ext), htmlText(real.expected));
        // Not "open this in VLC": we just said nothing will play it, and sending
        // someone off to prove that for themselves is how this bug got reported.
        callToAction = htmlText(tr("The raw URL, if you want to look for yourself:"));
    } else if (!isBrowserPlayable(fileName)) {
        notice = htmlText(tr("Your browser probably cannot decode %1."))
                     .arg(strong(QLatin1Char('.') + ext));
    }

    if (!notice.isEmpty()) {
        html += QStringLiteral(
            "<div class=\"warn\"><p>%1 %3</p>"
            "<form onsubmit=\"return false\">"
            "<input id=\"u\" readonly value=\"%2\">"
            "<button id=\"c\">%4</button></form></div>"
            // resolved by the browser rather than a URL built on the server: the daemon
            // does not reliably know the scheme, host or port it was reached
            // through, and the browser does.
            "<script>"
            "var i=document.getElementById('u');"
            "i.value=new URL(i.value,location.href).href;"
            "document.getElementById('c').onclick=function(){"
            "i.select();"
            // navigator.clipboard is undefined over plain HTTP to anything but
            // localhost, which is the common case for a core on the LAN.
            "if(navigator.clipboard)navigator.clipboard.writeText(i.value);"
            "else document.execCommand('copy');"
            "this.textContent='%5';"
            "};"
            "</script>").arg(notice, src, callToAction, htmlText(tr("Copy")),
                             WebTemplateEngine::jsEscape(tr("Copied")));
    }

    html += QStringLiteral("<p><a href=\"%1\">%2</a></p>")
                .arg(incomingHref(QStringLiteral("incoming/download"), token, lang,
                                  QStringLiteral("file"), relPath),
                     htmlText(tr("Download this file")));
    html += QStringLiteral("</body></html>");
    return html.toUtf8();
}

// ---------------------------------------------------------------------------
// Template web interface — Login
// ---------------------------------------------------------------------------

namespace {
[[nodiscard]] QUrlQuery formBody(const QByteArray& body);   // defined with the Usenet handlers

}

QHttpServerResponse WebServer::handlePost(const QHttpServerRequest& request)
{
    if (!m_sessionManager || !m_templateEngine || !m_templateEngine->isValid())
        return QHttpServerResponse(QByteArrayLiteral("text/plain"),
            QByteArrayLiteral("Web interface not configured"),
            QHttpServerResponse::StatusCode::InternalServerError);

    // a file upload (Torrents, Hoster) is multipart: its text fields read as a form body
    QList<WebUpload> uploads;
    QUrlQuery form;
    const QList<FormPart> parts =
        multipartParts(request.headers().combinedValue(QByteArrayLiteral("Content-Type")), request.body());
    if (parts.isEmpty()) {
        form = formBody(request.body());
    } else {
        QStringList fields;
        for (const FormPart& part : parts) {
            if (part.fileName) {
                // an empty file input still sends a nameless part
                if (!part.fileName->isEmpty() && !part.data.isEmpty())
                    uploads.append({part.name, *part.fileName, part.data});
                continue;
            }
            fields << QString::fromLatin1(QUrl::toPercentEncoding(part.name)) + u'='
                          + QString::fromLatin1(QUrl::toPercentEncoding(QString::fromUtf8(part.data)));
        }
        form = QUrlQuery(fields.join(u'&'));
    }
    const WebSessionCheck ses = webSession(request);
    if (!ses.valid || form.hasQueryItem(QStringLiteral("p")))
        return handleLogin(request, form);

    // The cookie is SameSite=Strict already; this covers browsers that ignore it.
    if (!sameOrigin(request))
        return QHttpServerResponse(QByteArrayLiteral("text/plain"),
            QByteArrayLiteral("Cross-site request refused"),
            QHttpServerResponse::StatusCode::Forbidden);

    const QString page = form.queryItemValue(QStringLiteral("w"));
    if (page == QStringLiteral("logout")) {
        m_sessionManager->logout(ses.id);
        const TranslationRouter::Scope language(m_translations, webLanguage({}));
        QHttpServerResponse resp = loginPage({});
        QHttpHeaders hdrs = resp.headers();
        hdrs.append(QHttpHeaders::WellKnownHeader::SetCookie, sessionCookie({}, isHttps()));
        resp.setHeaders(std::move(hdrs));
        return resp;
    }

    const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
    const QString activePage = page.isEmpty() ? QStringLiteral("transfer") : page;
    if (ses.admin)
        dispatchActions(form, activePage, uploads);
    else if (activePage == QStringLiteral("add") || activePage == QStringLiteral("speed")
             || activePage == QStringLiteral("scheduler") || activePage == QStringLiteral("messages")) {
        notices().uiFailed = true;
        notices().ui = tr("Guests cannot change anything.");
    }

    // Answer with a redirect, so a reload shows the page and repeats nothing. `ret`: the page
    // the action came from (speed menu, drag and drop), plus at most one hex argument.
    static const QRegularExpression retRe(QStringLiteral("^[a-z0-9]+(&[a-z]+=[0-9A-Za-z]{0,64})?$"));
    if (const QString ret = form.queryItemValue(QStringLiteral("ret"), QUrl::FullyDecoded); retRe.match(ret).hasMatch())
        return redirectTo(QStringLiteral("?w=") + ret);
    // pseudo pages that only act
    const QString shown = activePage == QStringLiteral("speed") || activePage == QStringLiteral("add")
        ? QStringLiteral("transfer") : activePage;
    return redirectTo(QStringLiteral("?w=%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(shown))));
}

QHttpServerResponse WebServer::handleLogin(const QHttpServerRequest& request, const QUrlQuery& form)
{
    // No session yet, so the login page speaks the app's language.
    const TranslationRouter::Scope language(m_translations, webLanguage({}));

    const QString password = form.queryItemValue(QStringLiteral("p"), QUrl::FullyDecoded);
    // Where to go after the login: only the Add Link page, with its link percent-encoded.
    static const QRegularExpression nextRe(QStringLiteral("^addlink&link=[A-Za-z0-9%._~-]{1,24000}$"));
    QString next = form.queryItemValue(QStringLiteral("next"), QUrl::FullyDecoded);
    if (!nextRe.match(next).hasMatch())
        next.clear();

    // No admin password configured — deny login with clear message
    if (m_config.adminPasswordHash.isEmpty()
        && !(m_config.guestEnabled && !m_config.guestPasswordHash.isEmpty())) {
        return loginPage(QStringLiteral("<p class=\"failed\">%1</p>").arg(htmlText(
            tr("Access denied — no password configured. Set a password in Options → Web Interface."))), next);
    }

    if (password.isEmpty())
        return loginPage({}, next);

    // A client that keeps guessing waits, and its guess is not even looked at.
    const QString client = request.remoteAddress().toString();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (const int wait = m_sessionManager->loginWaitSeconds(client, now); wait > 0) {
        QHttpServerResponse resp = loginPage(QStringLiteral("<p class=\"failed\">%1</p>").arg(htmlText(
            tr("Too many failed logins. Try again in %n second(s).", nullptr, wait))), next);
        QHttpHeaders hdrs = resp.headers();
        hdrs.append(QHttpHeaders::WellKnownHeader::RetryAfter, QByteArray::number(wait));
        resp.setHeaders(std::move(hdrs));
        return resp;
    }

    // Hash the password and attempt login
    const QByteArray passwordHash = QCryptographicHash::hash(
        password.toUtf8(), QCryptographicHash::Sha256).toHex();

    const QString sessionId = m_sessionManager->login(
        QString::fromLatin1(passwordHash),
        m_config.adminPasswordHash,
        m_config.guestPasswordHash,
        m_config.guestEnabled);

    if (sessionId.isEmpty()) {
        m_sessionManager->noteLoginFailure(client, now);
        logWarning(QStringLiteral("WebServer: failed login from %1").arg(client));
        return loginPage(
            QStringLiteral("<p class=\"failed\">%1</p>").arg(htmlText(tr("Login failed"))), next);
    }
    m_sessionManager->noteLoginSuccess(client);

    // The session travels in a cookie the page's scripts cannot read and other
    // sites cannot send; it never appears in a URL or in the page.
    QHttpServerResponse resp = redirectTo(next.isEmpty() ? QStringLiteral("?w=transfer") : QStringLiteral("?w=") + next);
    QHttpHeaders hdrs = resp.headers();
    hdrs.append(QHttpHeaders::WellKnownHeader::SetCookie, sessionCookie(sessionId, isHttps()));
    resp.setHeaders(std::move(hdrs));
    return resp;
}

QHttpServerResponse WebServer::handleTicket(const QByteArray& ticket)
{
    const qsizetype dot = ticket.indexOf('.');
    const QString session = dot > 0 ? m_sessionManager->loginByTicket(ticket.left(dot), ticket.mid(dot + 1),
                                                                      QDateTime::currentMSecsSinceEpoch())
                                    : QString();
    if (session.isEmpty())
        return loginPage({});   // used or too old: the password it is
    // a page that goes on by itself, not a redirect: after a hop from another app the browser
    // keeps the SameSite=Strict cookie at home
    QHttpServerResponse resp(QByteArrayLiteral("text/html"),
        QByteArrayLiteral("<!DOCTYPE html><html><head><meta http-equiv=\"refresh\" content=\"0;url=?w=transfer\">"
                          "<title>eMule Qt</title></head><body></body></html>"));
    QHttpHeaders hdrs = resp.headers();
    hdrs.append(QHttpHeaders::WellKnownHeader::SetCookie, sessionCookie(session, isHttps()));
    hdrs.append(QHttpHeaders::WellKnownHeader::CacheControl, QByteArrayLiteral("no-store"));
    hdrs.append(QByteArrayLiteral("Referrer-Policy"), QByteArrayLiteral("no-referrer"));
    resp.setHeaders(std::move(hdrs));
    return resp;
}

// ---------------------------------------------------------------------------
// Template web interface — Page dispatch
// ---------------------------------------------------------------------------

QHttpServerResponse WebServer::handlePage(const QHttpServerRequest& request)
{
    // Until a session says otherwise, the app's language.
    const TranslationRouter::Scope appLanguage(m_translations, webLanguage({}));

    if (!m_templateEngine || !m_templateEngine->isValid() || !m_sessionManager)
        return loginPage({});

    const QUrlQuery query(request.url());
    const QString page = query.queryItemValue(QStringLiteral("w"));
    if (query.hasQueryItem(QStringLiteral("ticket")))
        return handleTicket(query.queryItemValue(QStringLiteral("ticket")).toLatin1());

    // The session comes from the cookie alone; an id in the URL is not one.
    const QString ses = webSession(request).id;
    if (ses.isEmpty()) {
        // A magnet the browser handed over: the SameSite cookie stays home on that hop, so
        // the login carries the link on to the Add Link page.
        if (page == QStringLiteral("addlink"))
            return loginPage({}, QStringLiteral("addlink&link=") + QString::fromLatin1(QUrl::toPercentEncoding(
                query.queryItemValue(QStringLiteral("link"), QUrl::FullyDecoded).left(8000))));
        return loginPage({});
    }

    // The header's language menu, guests included. Idempotent, so a reload that
    // repeats it is harmless; empty follows the app again.
    if (query.hasQueryItem(QStringLiteral("setlang"))) {
        const QString code = query.queryItemValue(QStringLiteral("setlang"));
        if (code.isEmpty() || (m_translations && m_translations->isUsable(code)))
            m_sessionManager->setLanguage(ses, code);
    }
    const TranslationRouter::Scope language(m_translations, webLanguage(ses));

    // A GET only shows: every action is a POST (handlePost), so a link, a reload
    // or a prefetch can change nothing.
    const QString activePage = page.isEmpty() || page == QStringLiteral("logout")
        ? QStringLiteral("transfer") : page;

    // The Usenet page polls these instead of reloading, which keeps its
    // selection, expanded rows and scroll position.
    if (activePage == QStringLiteral("usenet")) {
        const QString part = query.queryItemValue(QStringLiteral("part"));
        if (part == QStringLiteral("list")) {
            // The page polls this while open: keep its stream tokens alive
            m_streamTokens.touchScope(webTokenScope(ses));
            return QHttpServerResponse(QByteArrayLiteral("text/html"),
                                       buildUsenetList(ses, query).toUtf8());
        }
        if (part == QStringLiteral("details")) {
            return QHttpServerResponse(
                QByteArrayLiteral("text/html"),
                buildUsenetDetails(ses, query.queryItemValue(QStringLiteral("id"), QUrl::FullyDecoded))
                    .toUtf8());
        }
    }

    return renderPage(activePage, ses, query);
}

// ---------------------------------------------------------------------------
// Action dispatch — execute URL param actions before rendering
// ---------------------------------------------------------------------------

void WebServer::dispatchActions(const QUrlQuery& query, const QString& page, const QList<WebUpload>& uploads)
{
    // --- ED2K link addition (any page, param "ed2k") ---
    // First: the page branches below return early (MFC WebServer.cpp:1396 runs it unconditionally)
    // FullyDecoded: PrettyDecoded leaves the '|' separators as %7C
    // several when links are dropped or pasted onto a page
    // optional "cat" as MFC (WEB_ADDDOWNLOADS); absent: none
    if (m_downloadQueue) {
        uint32 cat = query.queryItemValue(QStringLiteral("cat")).toUInt();
        if (!m_preferences || cat >= uint32(m_preferences->categoryCount()))
            cat = 0;
        for (const QString& ed2k : query.allQueryItemValues(QStringLiteral("ed2k"), QUrl::FullyDecoded))
            if (!ed2k.isEmpty())
                m_downloadQueue->addDownloadFromED2KLink(ed2k, {}, cat);
    }

    // --- Transfer actions (page=transfer, param "op") ---
    if (page == QStringLiteral("transfer")) {
        const QString op = query.queryItemValue(QStringLiteral("op"));
        if (op.isEmpty())
            return;

        webEd3kTransferAction(query, op);
        if (op == QStringLiteral("clearcompleted")) {
            if (m_downloadQueue) {
                QList<PartFile*> toRemove;
                for (auto* file : m_downloadQueue->files()) {
                    if (file->status() == PartFileStatus::Complete)
                        toRemove.append(file);
                }
                for (auto* file : toRemove)
                    m_downloadQueue->removeFile(file);
            }
            return;
        }

        // All other transfer ops name one file, or several ticked in the list
        if (!m_downloadQueue)
            return;
        for (const QString& hashStr : query.allQueryItemValues(QStringLiteral("file"))) {
            std::array<uint8, 16> hash{};
            if (hashStr.size() != 32 || decodeBase16(hashStr, hash.data(), 16) != 16)
                continue;
            auto* file = m_downloadQueue->fileByID(hash.data());
            if (!file)
                continue;

            if (op == QStringLiteral("stop"))
                file->stopFile();
            else if (op == QStringLiteral("pause"))
                file->pauseFile();
            else if (op == QStringLiteral("resume"))
                file->resumeFile();
            else if (op == QStringLiteral("cancel"))
                m_downloadQueue->cancelFile(file);   // frees the file
            else if (op == QStringLiteral("priolow")) {
                file->setAutoDownPriority(false);
                file->setDownPriority(kPrLow);
            } else if (op == QStringLiteral("prionormal")) {
                file->setAutoDownPriority(false);
                file->setDownPriority(kPrNormal);
            } else if (op == QStringLiteral("priohigh")) {
                file->setAutoDownPriority(false);
                file->setDownPriority(kPrHigh);
            } else if (op == QStringLiteral("prioauto")) {
                file->setAutoDownPriority(true);
                file->setDownPriority(kPrHigh);
            } else if (op == QStringLiteral("category")) {
                bool ok = false;
                const uint32 cat = query.queryItemValue(QStringLiteral("cat")).toUInt(&ok);
                if (ok)
                    (void)ops::setDownloadCategory(hashStr, cat);
            }
        }
        return;
    }

    // --- Server actions (page=server, param "c") ---
    if (page == QStringLiteral("server")) {
        const QString cmd = query.queryItemValue(QStringLiteral("c"));
        if (cmd.isEmpty())
            return;

        if (cmd == QStringLiteral("connect")) {
            const QString ip = query.queryItemValue(QStringLiteral("ip"));
            const uint16 port = query.queryItemValue(QStringLiteral("port")).toUShort();
            if (!ip.isEmpty() && port > 0 && m_serverList && m_serverConnect) {
                // Same rule as ops::connectToServer: same server is a no-op
                auto* srv = m_serverList->findByAddress(ip, port);
                if (srv && !m_serverConnect->isConnectedOrConnectingTo(srv))
                    m_serverConnect->connectToServer(srv);
            } else if (m_serverConnect) {
                m_serverConnect->connectToAnyServer();
            }
        } else if (cmd == QStringLiteral("disconnect")) {
            if (m_serverConnect)
                m_serverConnect->disconnect();
        } else {
            // Commands that require a specific server
            const QString ip = query.queryItemValue(QStringLiteral("ip"));
            const uint16 port = query.queryItemValue(QStringLiteral("port")).toUShort();
            if (ip.isEmpty() || port == 0 || !m_serverList)
                return;
            auto* srv = m_serverList->findByAddress(ip, port);
            if (!srv)
                return;

            const bool wasStatic = srv->isStaticMember();
            if (cmd == QStringLiteral("remove")) {
                m_serverList->removeServer(srv);
                return;
            }
            if (cmd == QStringLiteral("addtostatic"))
                srv->setStaticMember(true);
            else if (cmd == QStringLiteral("removefromstatic"))
                srv->setStaticMember(false);
            else if (cmd == QStringLiteral("priolow"))
                srv->setPreference(ServerPriority::Low);
            else if (cmd == QStringLiteral("prionormal"))
                srv->setPreference(ServerPriority::Normal);
            else if (cmd == QStringLiteral("priohigh"))
                srv->setPreference(ServerPriority::High);

            // Persist static membership/priority, or it's lost on restart (#26)
            if (wasStatic || srv->isStaticMember())
                m_serverList->saveStaticServers(QDir(thePrefs.configDir()).filePath(
                    QStringLiteral("staticservers.dat")));
        }
        return;
    }

    if (page == QStringLiteral("search")) {
        webSearchAction(query);
        return;
    }
    if (page == QStringLiteral("torrents")) {
        webTorrentAction(query, uploads);
        return;
    }
    if (page == QStringLiteral("hoster")) {
        webHosterAction(query, uploads);
        return;
    }
    if (page == QStringLiteral("options")) {
        if (query.hasQueryItem(QStringLiteral("saveprefs")))
            webOptionsAction(query);
        return;
    }
    if (page == QStringLiteral("messages")) {
        webMessagesAction(query);
        return;
    }
    if (page == QStringLiteral("scheduler")) {
        webSchedulerAction(query);
        return;
    }
    if (page == QStringLiteral("speed")) {
        webSpeedAction(query);
        return;
    }
    if (page == QStringLiteral("add")) {
        webAddAction(query, uploads);
        return;
    }

    // --- Kad actions (page=kad, param "c") ---
    if (page == QStringLiteral("kad")) {
        const QString cmd = query.queryItemValue(QStringLiteral("c"));
        if (cmd == QStringLiteral("connect")) {
            if (auto* kadInst = kad::Kademlia::instance())
                kadInst->start();
        } else if (cmd == QStringLiteral("disconnect")) {
            if (auto* kadInst = kad::Kademlia::instance())
                kadInst->stop();
        } else if (cmd == QStringLiteral("rcfirewall")) {
            if (auto* kadInst = kad::Kademlia::instance())
                (void)kadInst->recheckFirewalled();
        }
        return;
    }
}

void WebServer::webSearchAction(const QUrlQuery& form)
{
    if (!m_searchList)
        return;

    // Ticked results: queue them, with what the result knows about its sources.
    const QStringList picks = form.allQueryItemValues(QStringLiteral("downloads"));
    if (!picks.isEmpty()) {
        int added = 0;
        QString notCreated;
        const int category = pickedCategory(form, notCreated);
        QList<std::array<uint8, 16>> metaRows;
        for (const QString& pick : picks) {
            std::array<uint8, 16> hash{};
            if (pick.size() != 32 || decodeBase16(pick, hash.data(), 16) != 16)
                continue;
            const SearchFile* result = m_searchList->searchFileByHash(hash.data(), m_webSearchID);
            if (!result)
                continue;
            if (result->isMetaResult()) {
                metaRows.append(hash);
                continue;
            }
            if (!m_downloadQueue)
                continue;
            if (m_downloadQueue->addDownloadFromED2KLink(result->getED2kLink(),
                                                         DownloadQueue::defaultTempDir(uint32(category)),
                                                         uint32(category)))
                ++added;
            if (PartFile* file = m_downloadQueue->fileByID(hash.data()))
                m_downloadQueue->seedFromSearchResult(file, *result);
        }
        notices().searchFailed = false;
        if (metaRows.isEmpty() || added > 0)
            notices().search = tr("%n download(s) added", nullptr, added);
        if (!notCreated.isEmpty()) {
            QString& notice = notices().search;
            notices().searchFailed = true;
            notice += (notice.isEmpty() ? QString() : QStringLiteral(" — "))
                + tr("%1: %2").arg(notCreated, tr("category not created"));
        }
        if (!metaRows.isEmpty())
            grabWebMetaRows(metaRows, category);
        return;
    }

    const QString expression = form.queryItemValue(QStringLiteral("tosearch"), QUrl::FullyDecoded).trimmed();
    if (expression.isEmpty())
        return;

    SearchParams params;
    params.expression = expression;
    params.keyword = expression;
    params.searchTitle = expression;
    params.fileType = form.queryItemValue(QStringLiteral("type"), QUrl::FullyDecoded);
    const QString method = form.queryItemValue(QStringLiteral("method"));
    // the short names are those of older and MFC templates
    params.type = method == QStringLiteral("kademlia") || method == QStringLiteral("kad") ? SearchType::Kademlia
                : method == QStringLiteral("global") || method == QStringLiteral("ed2kGlobal") ? SearchType::Ed2kGlobal
                : method == QStringLiteral("automatic") ? SearchType::Automatic
                : method == QStringLiteral("allNetworks") ? SearchType::AllNetworks
                : method == QStringLiteral("ed3k") ? SearchType::Ed3k
                : method == QStringLiteral("usenetServer") ? SearchType::MetaUsenet
                : method == QStringLiteral("torrentServer") ? SearchType::MetaTorrent
                : method == QStringLiteral("webServer") ? SearchType::MetaWeb
                                                       : SearchType::Ed2kServer;
    // the ticked networks: their servers' catalogues are asked too
    if (canBlendMetaSearch(params.type)) {
        const auto ticked = [&form](const char* key) {
            return form.queryItemValue(QLatin1StringView(key)) == QLatin1String("1");
        };
        m_webBlendMeta = (ticked("usenet") ? kBlendMetaUsenet : 0) | (ticked("torrent") ? kBlendMetaTorrent : 0)
                       | (ticked("web") ? kBlendMetaWeb : 0);
        params.blendMeta = m_webBlendMeta;
    }

    notices().searchFailed = true;   // the notices below all say why nothing was sent

    // One result page, one search: the previous one makes room.
    if (m_webSearchID != 0)
        removeSearch(*m_searchList, std::exchange(m_webSearchID, 0));

    const SearchStartResult outcome = startSearch(*m_searchList, params);
    if (!outcome.ok) {
        notices().search = outcome.error;
        return;
    }
    m_webSearchID = outcome.searchID;
    m_webSearchTitle = expression;
    if (!outcome.started) {
        // Kept: it is sent as soon as it can be, and this page then fills by itself.
        notices().searchFailed = false;
        notices().search = tr("Not sent yet — the search is waiting (%1) and starts by itself.")
                                .arg(outcome.reason);
        return;
    }
}

void WebServer::webOptionsAction(const QUrlQuery& form)
{
    if (!m_preferences)
        return;

    // All or nothing: one bad field and nothing is changed.
    const auto number = [&form](const char* key, uint32 max, bool& ok) {
        bool parsed = false;
        const uint32 v = form.queryItemValue(QLatin1StringView(key), QUrl::FullyDecoded).trimmed().toUInt(&parsed);
        if (!parsed || v > max)
            ok = false;
        return v;
    };
    bool ok = true;
    const QString nick = form.queryItemValue(QStringLiteral("nick"), QUrl::FullyDecoded).trimmed();
    const uint32 maxDown = number("maxdown", UINT32_MAX, ok);
    const uint32 maxUp = number("maxup", UINT32_MAX, ok);
    const uint32 port = number("port", 65535, ok);
    const uint32 udpPort = number("udpport", 65535, ok);
    if (!ok || nick.isEmpty() || nick.size() > 50 || port == 0) {
        notices().prefsFailed = true;
        notices().prefs = tr("Nothing was saved: a value is missing or out of range.");
        return;
    }

    notices().prefsFailed = false;
    // The daemon's own apply path: moves the ports when it can and says if not
    if (m_apiBackend) {
        const PrefChanges changes{
            {QStringLiteral("nick"), nick},
            {QStringLiteral("maxDownload"), qint64{maxDown}},
            {QStringLiteral("maxUpload"), qint64{maxUp}},
            {QStringLiteral("port"), qint64{port}},
            {QStringLiteral("udpPort"), qint64{udpPort}},
        };
        const ApiBackend::PrefApplyReport report = m_apiBackend->applyPreferences(changes);
        if (!report.status.ok()) {
            notices().prefsFailed = true;
            notices().prefs = tr("Not saved: %1").arg(report.status.message);
            return;
        }
        switch (report.ports) {
        case PortApplyResult::Applied:
            notices().prefs = tr("Saved. Now listening on TCP %1, UDP %2.")
                                   .arg(report.tcpPort).arg(report.udpPort);
            break;
        case PortApplyResult::RestartRequired:
            notices().prefs = tr("Saved. The new ports are used after a restart.");
            break;
        case PortApplyResult::BindFailed:
            notices().prefsFailed = true;
            notices().prefs = tr("Saved, but a new port is in use. Still listening on TCP %1, "
                                  "UDP %2.").arg(report.tcpPort).arg(report.udpPort);
            break;
        case PortApplyResult::Unchanged:
            notices().prefs = tr("Saved.");
            break;
        }
        return;
    }

    // No daemon behind it (tests): store only
    const bool portsChanged = port != m_preferences->port() || udpPort != m_preferences->udpPort();
    m_preferences->setNick(nick);
    m_preferences->setMaxDownload(maxDown);
    m_preferences->setMaxUpload(maxUp);
    m_preferences->setPort(static_cast<uint16>(port));
    m_preferences->setUdpPort(static_cast<uint16>(udpPort));
    m_preferences->save();
    if (m_serverConnect) {
        auto cfg = m_serverConnect->config();
        cfg.userNick = nick;
        m_serverConnect->setConfig(cfg);
    }
    notices().prefs = portsChanged ? tr("Saved. The new ports are used after a restart.") : tr("Saved.");
}

QHttpServerResponse WebServer::renderPage(const QString& page, const QString& sessionId,
                                          const QUrlQuery& query)
{
    const bool isAdmin = m_sessionManager->isAdmin(sessionId);
    // A live poll hands back the page's stream token: reused while valid (mintPageStreamToken)
    m_reuseStreamToken = query.queryItemValue(QStringLiteral("st")).left(64);

    // Build header vars
    QHash<QString, QString> headerVars;
    headerVars[QStringLiteral("CharSet")] = QStringLiteral("UTF-8");
    headerVars[QStringLiteral("eMuleAppName")] = QStringLiteral("eMule");
    headerVars[QStringLiteral("version")] = QString(kAppVersion);
    headerVars[QStringLiteral("WebControl")] = htmlText(tr("Web Control Panel"));
    headerVars[QStringLiteral("HtmlLang")] = htmlText(htmlLangCode(webLanguage(sessionId)));
    headerVars[QStringLiteral("LanguageOptions")] = languageOptions(sessionId);

    // Connection status
    if (m_serverConnect) {
        headerVars[QStringLiteral("ServerName")] = htmlText(m_serverConnect->currentServer()
            ? m_serverConnect->currentServer()->name()
            : BindAddress::outboundAllowed() ? tr("Not connected")
                                             : tr("Blocked: network interface not available"));
        headerVars[QStringLiteral("Connected")] = m_serverConnect->isConnected()
            ? QStringLiteral("1") : QStringLiteral("0");
    }

    // Speed info
    if (m_statistics) {
        headerVars[QStringLiteral("Speed")] = QStringLiteral("%1 / %2")
            .arg(QString::number(m_statistics->rateDown(), 'f', 1),
                 QString::number(m_statistics->rateUp(), 'f', 1));
        headerVars[QStringLiteral("SpeedDown")] = QString::number(m_statistics->rateDown(), 'f', 1);
        headerVars[QStringLiteral("SpeedUp")] = QString::number(m_statistics->rateUp(), 'f', 1);
    }

    // Transfer count
    if (m_downloadQueue)
        headerVars[QStringLiteral("TransferCount")] = QString::number(m_downloadQueue->fileCount());

    addUiHeaderVars(headerVars, isAdmin);

    // Admin controls
    headerVars[QStringLiteral("IsAdmin")] = isAdmin ? QStringLiteral("1") : QStringLiteral("0");
    headerVars[QStringLiteral("AdminAllowHiLevFunc")] = (isAdmin && m_config.adminAllowHiLevFunc)
        ? QStringLiteral("1") : QStringLiteral("0");

    // Active page highlighting
    static const QStringList pages = {
        QStringLiteral("transfer"), QStringLiteral("server"), QStringLiteral("search"),
        QStringLiteral("shared"), QStringLiteral("stats"), QStringLiteral("graphs"),
        QStringLiteral("options"), QStringLiteral("sinfo"), QStringLiteral("log"),
        QStringLiteral("debuglog"), QStringLiteral("kad"), QStringLiteral("myinfo"),
        QStringLiteral("usenet"), QStringLiteral("torrents"), QStringLiteral("hoster"),
        QStringLiteral("ed3k"), QStringLiteral("messages"), QStringLiteral("scheduler"),
        QStringLiteral("addlink"), QStringLiteral("clients")
    };
    for (const auto& p : pages) {
        headerVars[QStringLiteral("Page_") + p] = (p == page)
            ? QStringLiteral("active") : QString();
    }

    // Build the page content
    QString content;
    if (page == QStringLiteral("transfer"))
        content = buildTransferPage(isAdmin, sessionId);
    else if (page == QStringLiteral("server"))
        content = buildServerListPage(isAdmin, sessionId);
    else if (page == QStringLiteral("search"))
        content = buildSearchPage(isAdmin);
    else if (page == QStringLiteral("shared"))
        content = buildSharedFilesPage(isAdmin, sessionId);
    else if (page == QStringLiteral("stats"))
        content = buildStatisticsPage();
    else if (page == QStringLiteral("graphs"))
        content = buildGraphsPage();
    else if (page == QStringLiteral("options"))
        content = buildPreferencesPage(isAdmin);
    else if (page == QStringLiteral("sinfo"))
        content = buildServerInfoPage();
    else if (page == QStringLiteral("log"))
        content = buildLogPage();
    else if (page == QStringLiteral("debuglog"))
        content = buildDebugLogPage();
    else if (page == QStringLiteral("kad"))
        content = buildKadPage(sessionId);
    else if (page == QStringLiteral("myinfo"))
        content = buildMyInfoPage();
    else if (page == QStringLiteral("usenet"))
        content = buildUsenetPage(isAdmin, sessionId, query);
    else if (page == QStringLiteral("torrents"))
        content = buildTorrentsPage(isAdmin, sessionId, query);
    else if (page == QStringLiteral("hoster"))
        content = buildHosterPage(isAdmin, query);
    else if (page == QStringLiteral("ed3k"))
        content = buildEd3kPage();
    else if (page == QStringLiteral("messages"))
        content = buildMessagesPage(isAdmin, query);
    else if (page == QStringLiteral("scheduler"))
        content = buildSchedulerPage(isAdmin);
    else if (page == QStringLiteral("addlink"))
        content = buildAddLinkPage(isAdmin, query);
    else if (page == QStringLiteral("clients"))
        content = WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("CLIENTS")));
    else
        content = buildTransferPage(isAdmin, sessionId);
    m_reuseStreamToken.clear();

    // Inject stylesheet into header via [StyleSheet] variable, then assemble page
    headerVars[QStringLiteral("StyleSheet")] =
        m_templateEngine->section(QStringLiteral("HEADER_STYLESHEET"));
    const QString header = WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("HEADER")), headerVars);
    const QString footer = WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("FOOTER")));

    const QString fullPage = header + content + footer;
    return QHttpServerResponse(QByteArrayLiteral("text/html"), fullPage.toUtf8());
}

// ---------------------------------------------------------------------------
// Template web interface — Static file serving
// ---------------------------------------------------------------------------

QHttpServerResponse WebServer::handleStaticFile(const QString& path)
{
    // Traversal guard, theme override and existence check all live in the resolver.
    // A rejected path now 404s rather than 403s -- a 403 confirms the guard fired and
    // so leaks whether the path exists.
    const QString filePath = resolveWebAsset(path);
    QFile file(filePath);
    if (filePath.isEmpty() || !file.open(QIODevice::ReadOnly)) {
        return QHttpServerResponse(QHttpServerResponse::StatusCode::NotFound);
    }

    const QByteArray data = file.readAll();
    // was: mimeTypeForFile(path), which opened the file a second time
    const QMimeDatabase mimeDb;
    auto mimeType = mimeDb.mimeTypeForFile(filePath, QMimeDatabase::MatchExtension);
    if (mimeType.isDefault())
        mimeType = mimeDb.mimeTypeForData(data);

    QHttpServerResponse resp(mimeType.name().toUtf8(), data);

    // Cache static assets for 1 hour
    auto hdrs = resp.headers();
    hdrs.append(QHttpHeaders::WellKnownHeader::CacheControl,
                QStringLiteral("public, max-age=3600"));
    resp.setHeaders(std::move(hdrs));

    return resp;
}

// ---------------------------------------------------------------------------
// Template page builders
// ---------------------------------------------------------------------------

QString WebServer::buildTransferPage(bool isAdmin, const QString& sessionId)
{
    QHash<QString, QString> vars;

    // Build download list
    QString downLines;
    if (m_downloadQueue) {
        const QString lineTmpl = m_templateEngine->section(QStringLiteral("TRANSFER_DOWN_LINE"));
        const QList<DownloadCategory> categories = m_preferences ? m_preferences->categories() : QList<DownloadCategory>{};
        int index = 0;
        for (const auto* file : m_downloadQueue->files()) {
            QHash<QString, QString> lineVars;
            // The engine substitutes raw, so anything user-supplied has to be
            // escaped here or a file named with a "<" injects markup.
            lineVars[QStringLiteral("DownloadFileName")] = htmlText(file->fileName());
            lineVars[QStringLiteral("DownloadFileType")] = webFileTypeToken(file->fileName());
            lineVars[QStringLiteral("DownloadCommentIcon")] = webCommentToken(*file);
            lineVars[QStringLiteral("DownloadRating")] =
                webRatingToken(*file, m_preferences && m_preferences->indicateRatings());
            lineVars[QStringLiteral("DownloadRatingTitle")] =
                htmlText(webRatingTitle(*file));
            // Never reads here: a pool read fills it for the next page load
            const ContainerCheck& cc = file->requestContainerCheck();
            lineVars[QStringLiteral("DownloadFake")] =
                webContainerToken(cc);
            lineVars[QStringLiteral("DownloadFakeTitle")] =
                htmlText(containerWarningText(cc, file->fileName()));
            const FakeFileVerdict& verdict = file->fakeVerdict();
            const QString band = confidenceId(verdict.band);
            lineVars[QStringLiteral("DownloadConfidence")] = htmlText(confidenceText(band, verdict.score));
            lineVars[QStringLiteral("DownloadConfidenceKey")] = band;
            lineVars[QStringLiteral("DownloadConfidenceTitle")] =
                htmlText(confidenceTooltip(band, verdict.score, verdict.reasonIds()));
            lineVars[QStringLiteral("DownloadFileSize")] = formatByteSize(file->fileSize());
            lineVars[QStringLiteral("DownloadFileHash")] = md4str(file->fileHash());
            lineVars[QStringLiteral("DownloadCompleted")] = formatByteSize(file->completedSize());
            lineVars[QStringLiteral("DownloadSpeed")] = formatByteRate(file->shownDatarate());
            // "ETA (bytes)" as the Qt list; blank once finished
            const PartFileStatus st = file->status();
            lineVars[QStringLiteral("DownloadRemaining")] =
                st == PartFileStatus::Complete || st == PartFileStatus::Completing
                    ? QString()
                    : formatRemaining(file->shownTimeRemaining(), qint64(file->fileSize() - file->completedSize()));
            lineVars[QStringLiteral("DownloadSources")] = QString::number(file->sourceCount());
            lineVars[QStringLiteral("DownloadPriority")] =
                htmlText(priorityText(file->downPriority(), file->isAutoDownPriority()));
            // the number behind a formatted cell: what the browser sorts by
            lineVars[QStringLiteral("DownloadSizeV")] = QString::number(file->fileSize());
            lineVars[QStringLiteral("DownloadCompletedV")] = QString::number(file->completedSize());
            lineVars[QStringLiteral("DownloadSpeedV")] = QString::number(file->shownDatarate());
            lineVars[QStringLiteral("DownloadRemainingV")] = QString::number(file->shownTimeRemaining());
            lineVars[QStringLiteral("DownloadPriorityV")] = QString::number(file->downPriority());
            lineVars[QStringLiteral("DownloadCatText")] = htmlText(file->category() < quint32(categories.size())
                    && file->category() > 0 ? categories.at(qsizetype(file->category())).displayName() : tr("No category"));

            double progress = file->fileSize() > 0
                ? static_cast<double>(file->completedSize()) * 100.0 / static_cast<double>(file->fileSize())
                : 0.0;
            lineVars[QStringLiteral("DownloadPercent")] = formatPercent(progress);

            // Status key for context menu JS (simple string for state-aware menu)
            QString statusKey;
            if (file->isStopped()) {
                lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_stopped");
                statusKey = QStringLiteral("stopped");
            } else {
                switch (file->status()) {
                case PartFileStatus::Ready:
                case PartFileStatus::Empty:
                    lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_downloading");
                    statusKey = QStringLiteral("downloading");
                    break;
                case PartFileStatus::Paused:
                    lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_paused");
                    statusKey = QStringLiteral("paused");
                    break;
                case PartFileStatus::Complete:
                    lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_complete");
                    statusKey = QStringLiteral("complete");
                    break;
                case PartFileStatus::Error:
                    lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_error");
                    statusKey = QStringLiteral("error");
                    break;
                case PartFileStatus::WaitingForHash:
                case PartFileStatus::Hashing:
                    lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_waitinghash");
                    statusKey = QStringLiteral("hashing");
                    break;
                default:
                    lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_waiting");
                    statusKey = QStringLiteral("waiting");
                    break;
                }
            }
            lineVars[QStringLiteral("DownloadStatusKey")] = statusKey;
            lineVars[QStringLiteral("DownloadStatusText")] = htmlText(downloadStatusText(statusKey));
            lineVars[QStringLiteral("DownloadStatusTitle")] = lineVars[QStringLiteral("DownloadStatusText")];
            if (const QString& gone = file->missingFolder(); !gone.isEmpty()) {   // its disk unplugged
                lineVars[QStringLiteral("DownloadStatus")] = QStringLiteral("t_error");
                lineVars[QStringLiteral("DownloadStatusKey")] = QStringLiteral("error");
                lineVars[QStringLiteral("DownloadStatusText")] = htmlText(tr("Files missing"));
                lineVars[QStringLiteral("DownloadStatusTitle")] =
                    htmlText(tr("Files missing: %1 is not available").arg(gone));
                lineVars[QStringLiteral("DownloadPercent")] = formatPercent(0.0);
                lineVars[QStringLiteral("DownloadRemaining")] = QString();
            }
            lineVars[QStringLiteral("DownloadNetwork")] = QStringLiteral("eD2K");
            lineVars[QStringLiteral("DownloadCat")] = QString::number(file->category());
            lineVars[QStringLiteral("AdminHidden")] = isAdmin ? QString() : QStringLiteral("hidden");
            lineVars[QStringLiteral("DownloadIndex")] = QString::number(index++);

            downLines += WebTemplateEngine::substitute(lineTmpl, lineVars);
        }
    }

    qsizetype downCount = m_downloadQueue ? qsizetype(m_downloadQueue->fileCount()) : 0;
    downLines += ed3kTransferLines(isAdmin, downCount);   // one list, as the Qt GUI

    // Build upload list
    QString upLines;
    uint32 totalUpSpeed = 0;
    uint64 totalUpTransferred = 0;
    if (m_uploadQueue) {
        const QString lineTmpl = m_templateEngine->section(QStringLiteral("TRANSFER_UP_LINE"));
        int upIndex = 0;
        m_uploadQueue->forEachUploading([&](UpDownClient* client) {
            QHash<QString, QString> lineVars;
            lineVars[QStringLiteral("1")] = htmlText(client->userName());
            lineVars[QStringLiteral("ClientSoftV")] = htmlText(client->displaySoftwareStr());
            lineVars[QStringLiteral("2")] = client->uploadFile()
                ? htmlText(client->uploadFile()->fileName()) : QStringLiteral("?");

            const uint64 transferred = client->sessionUp();
            const uint32 delay = client->getUpStartTimeDelay();
            const double speed = delay > 0
                ? static_cast<double>(transferred) * 1000.0 / static_cast<double>(delay)
                : 0.0;

            lineVars[QStringLiteral("3")] = formatByteSize(transferred);
            lineVars[QStringLiteral("4")] = formatByteRate(speed);
            lineVars[QStringLiteral("UpTransferredV")] = QString::number(transferred);
            lineVars[QStringLiteral("UpSpeedV")] = QString::number(speed, 'f', 0);

            auto softToIcon = [](ClientSoftware soft) -> QString {
                switch (soft) {
                case ClientSoftware::eMule:        return QStringLiteral("0");
                case ClientSoftware::eDonkeyHybrid: return QStringLiteral("h");
                case ClientSoftware::eDonkey:      return QStringLiteral("0");
                case ClientSoftware::aMule:        return QStringLiteral("a");
                case ClientSoftware::MLDonkey:     return QStringLiteral("m");
                case ClientSoftware::Shareaza:     return QStringLiteral("s");
                case ClientSoftware::lphant:       return QStringLiteral("l");
                default:                           return QStringLiteral("u");
                }
            };

            lineVars[QStringLiteral("ClientState")] = QStringLiteral("uploading");
            lineVars[QStringLiteral("ClientSoft")] = softToIcon(client->clientSoft());
            lineVars[QStringLiteral("ClientExtra")] = QStringLiteral("none");
            lineVars[QStringLiteral("UserHash")] = md4str(client->userHash());
            lineVars[QStringLiteral("FileInfo")] = client->uploadFile()
                ? htmlText(client->uploadFile()->fileName()) : QString();
            lineVars[QStringLiteral("admin")] = isAdmin ? QStringLiteral("admin") : QString();
            lineVars[QStringLiteral("UploadIndex")] = QString::number(upIndex++);

            upLines += WebTemplateEngine::substitute(lineTmpl, lineVars);
            totalUpTransferred += transferred;
        });
        totalUpSpeed = m_uploadQueue->datarate();
    }

    QHash<QString, QString> transferVars;
    transferVars[QStringLiteral("DownloadFilesList")] = downLines;
    transferVars[QStringLiteral("UploadFilesList")] = upLines;
    transferVars[QStringLiteral("DownloadCount")] = QString::number(downCount);
    transferVars[QStringLiteral("TotalUpTransferred")] = formatByteSize(totalUpTransferred);
    transferVars[QStringLiteral("TotalUpSpeed")] = formatByteRate(totalUpSpeed);
    transferVars[QStringLiteral("StreamToken")] = mintPageStreamToken(sessionId);   // Preview menu item
    transferVars[QStringLiteral("AdminHidden")] = isAdmin ? QString() : QStringLiteral("hidden");
    // the toolbar's category menu
    QString catOptions;
    if (m_preferences) {
        const QList<DownloadCategory> cats = m_preferences->categories();
        for (qsizetype i = 0; i < cats.size(); ++i)
            catOptions += QStringLiteral("<option value=\"%1\">%2</option>")
                              .arg(QString::number(i), htmlText(i == 0 ? tr("All") : cats.at(i).displayName()));
    }
    transferVars[QStringLiteral("TransferCategoryOptions")] = catOptions;

    const QString downHeader = WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("TRANSFER_DOWN_HEADER")), transferVars);
    const QString downFooter = m_templateEngine->section(QStringLiteral("TRANSFER_DOWN_FOOTER"));
    const QString upHeader = WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("TRANSFER_UP_HEADER")), transferVars);
    // its total row and {{Total}} need the engine too
    const QString upFooter = WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("TRANSFER_UP_FOOTER")), transferVars);

    const QString transferList = WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("TRANSFER_LIST")), transferVars);

    return downHeader + downLines + downFooter + upHeader + upLines + upFooter;
}

QString WebServer::buildServerListPage(bool /*isAdmin*/, const QString& /*sessionId*/)
{
    QHash<QString, QString> vars;
    QString serverLines;

    if (m_serverList) {
        const QString lineTmpl = m_templateEngine->section(QStringLiteral("SERVER_LINE"));
        for (const auto& srv : m_serverList->servers()) {
            QHash<QString, QString> lineVars;
            // All three come from the servers themselves.
            lineVars[QStringLiteral("ServerName")] = htmlText(srv->name());
            lineVars[QStringLiteral("ServerAddr")] = htmlText(srv->address());
            // A dual-stack server's IPv6 on a second line of the address cell
            lineVars[QStringLiteral("ServerAddr6")] = srv->hasBothFamilies()
                ? QStringLiteral("<br>[%1]").arg(htmlText(srv->ipv6Address().toString()))
                : QString();
            lineVars[QStringLiteral("ServerPort")] = QString::number(srv->port());
            lineVars[QStringLiteral("ServerDescription")] = htmlText(srv->description());
            lineVars[QStringLiteral("ServerPing")] = QString::number(srv->ping());
            lineVars[QStringLiteral("ServerUsers")] = QString::number(srv->users());
            lineVars[QStringLiteral("ServerFiles")] = QString::number(srv->files());
            lineVars[QStringLiteral("ServerPriority")] = htmlText(srv->preference() == ServerPriority::High ? tr("High")
                : srv->preference() == ServerPriority::Low ? tr("Low") : tr("Normal"));
            lineVars[QStringLiteral("ServerStatic")] = srv->isStaticMember() ? htmlText(tr("Yes")) : QString();
            lineVars[QStringLiteral("ServerFailed")] = srv->isDisabled() ? htmlText(tr("Disabled"))
                                                                         : QString::number(srv->failedCount());
            lineVars[QStringLiteral("ServerDisabled")] = srv->isDisabled() ? QStringLiteral("1") : QStringLiteral("0");

            // currentServer() is the socket's copy; the id is shared with the list entry.
            const Server* cur = m_serverConnect ? m_serverConnect->currentServer() : nullptr;
            bool isConnected = cur && cur->serverId() == srv->serverId();
            lineVars[QStringLiteral("ServerStatus")] = isConnected
                ? QStringLiteral("connected") : QStringLiteral("disconnected");
            lineVars[QStringLiteral("ServerStatusText")] =
                htmlText(isConnected ? tr("Connected") : tr("Disconnected"));

            serverLines += WebTemplateEngine::substitute(lineTmpl, lineVars);
        }
    }

    vars[QStringLiteral("ServerList")] = serverLines;
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("SERVER_LIST")), vars);
}

QString WebServer::buildSearchPage(bool isAdmin)
{
    QHash<QString, QString> vars;
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    vars[QStringLiteral("SearchNotice")] = notices().search.isEmpty() ? QString()
        : QStringLiteral("<p%1>%2</p>").arg(notices().searchFailed ? QStringLiteral(" class=\"failed\"") : QString(),
                                            htmlText(std::exchange(notices().search, {})));
    vars[QStringLiteral("SearchResults")] = QString();
    const auto checked = [this](uint8 bit) {
        return (m_webBlendMeta & bit) ? QStringLiteral(" checked") : QString();
    };
    vars[QStringLiteral("BlendUsenet")] = checked(kBlendMetaUsenet);
    vars[QStringLiteral("BlendTorrent")] = checked(kBlendMetaTorrent);
    vars[QStringLiteral("BlendWeb")] = checked(kBlendMetaWeb);

    if (m_webSearchID != 0 && m_searchList && m_searchList->hasSearch(m_webSearchID)) {
        // Best sourced first; a page is no place for thousands of rows.
        static constexpr qsizetype kMaxRows = 500;
        QList<const SearchFile*> files;
        m_searchList->forEachResult(m_webSearchID, [&files](const SearchFile* f) { files.append(f); });
        std::ranges::sort(files, [](const SearchFile* a, const SearchFile* b) {
            return a->sourceCount() > b->sourceCount();
        });
        const qsizetype total = files.size();
        if (files.size() > kMaxRows)
            files.resize(kMaxRows);

        const QString lineTmpl = m_templateEngine->section(QStringLiteral("SEARCH_RESULT_LINE"));
        QString lines;
        for (const SearchFile* f : std::as_const(files)) {
            QHash<QString, QString> line;
            line[QStringLiteral("ResultName")] = htmlText(f->fileName());
            line[QStringLiteral("ResultFileType")] = webFileTypeToken(f->fileName());
            line[QStringLiteral("ResultNetwork")] = htmlText(webResultNetwork(*f));
            line[QStringLiteral("ResultSize")] = formatByteSize(f->fileSize());
            line[QStringLiteral("ResultSizeV")] = QString::number(f->fileSize());
            line[QStringLiteral("ResultHash")] = md4str(f->fileHash());
            line[QStringLiteral("ResultSources")] = QString::number(f->sourceCount());
            // for the row menu: data attributes, never script literals. Meta rows have no
            // eD2K link (a pseudo-hash); torrents the server's magnet, if any.
            QString ed2kLink;
            if (!f->isMetaResult()) {
                ED2KFileLink link;
                link.name = f->fileName();
                link.size = f->fileSize();
                std::memcpy(link.hash.data(), f->fileHash(), link.hash.size());
                ed2kLink = link.toLink({});
            }
            line[QStringLiteral("ResultED2kLink")] = htmlText(ed2kLink);
            line[QStringLiteral("ResultMagnet")] =
                htmlText(f->isMetaResult() && f->meta().isTorrent() ? f->meta().magnet : QString());
            const FakeFileVerdict& verdict = f->fakeVerdict();
            const QString band = f->hasFakeVerdict() ? confidenceId(verdict.band) : QString();
            line[QStringLiteral("ResultConfidence")] = htmlText(confidenceText(band, verdict.score));
            line[QStringLiteral("ResultConfidenceKey")] = band.isEmpty() ? QStringLiteral("none") : band;
            line[QStringLiteral("ResultConfidenceTitle")] =
                htmlText(confidenceTooltip(band, verdict.score, verdict.reasonIds()));
            lines += WebTemplateEngine::substitute(lineTmpl, line);
        }

        QHash<QString, QString> list;
        list[QStringLiteral("FormOff")] = vars[QStringLiteral("FormOff")];
        list[QStringLiteral("CategoryPicker")] = categoryPicker(isAdmin);
        list[QStringLiteral("SearchSummary")] = htmlText(
            tr("\"%1\": %n result(s)", nullptr, static_cast<int>(total)).arg(m_webSearchTitle));
        list[QStringLiteral("ResultHeader")] = m_templateEngine->section(QStringLiteral("SEARCH_RESULT_HEADER"));
        list[QStringLiteral("ResultLines")] = lines;
        vars[QStringLiteral("SearchResults")] = WebTemplateEngine::substitute(
            m_templateEngine->section(QStringLiteral("SEARCH_RESULTS")), list);
    }

    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("SEARCH")), vars);
}

QString WebServer::buildSharedFilesPage(bool /*isAdmin*/, const QString& sessionId)
{
    QHash<QString, QString> vars;
    QString sharedLines;

    if (m_sharedFiles) {
        const QString lineTmpl = m_templateEngine->section(QStringLiteral("SHARED_LINE"));
        m_sharedFiles->forEachFile([&](KnownFile* file) {
            QHash<QString, QString> lineVars;
            lineVars[QStringLiteral("SharedFileName")] = htmlText(file->fileName());
            lineVars[QStringLiteral("SharedFileType")] = webFileTypeToken(file->fileName());
            lineVars[QStringLiteral("SharedCommentIcon")] = webCommentToken(*file);
            lineVars[QStringLiteral("SharedRating")] =
                webRatingToken(*file, m_preferences && m_preferences->indicateRatings());
            lineVars[QStringLiteral("SharedRatingTitle")] =
                htmlText(webRatingTitle(*file));
            // Only what the daemon's background sweep has settled: this walks the whole
            // share, so it may not open files (SharedFileList::warmContainerChecks).
            const ContainerCheck& cc = file->containerCheckIfResolved();
            lineVars[QStringLiteral("SharedFake")] =
                webContainerToken(cc);
            lineVars[QStringLiteral("SharedFakeTitle")] =
                htmlText(containerWarningText(cc, file->fileName()));
            lineVars[QStringLiteral("SharedFileSize")] = formatByteSize(file->fileSize());
            lineVars[QStringLiteral("SharedFileHash")] = md4str(file->fileHash());
            lineVars[QStringLiteral("SharedRequests")] = QString::number(file->statistic.requests());
            lineVars[QStringLiteral("SharedAccepted")] = QString::number(file->statistic.accepts());
            lineVars[QStringLiteral("SharedTransferred")] = formatByteSize(file->statistic.transferred());
            lineVars[QStringLiteral("SharedPriority")] =
                htmlText(priorityText(file->upPriority(), file->isAutoUpPriority()));
            // very low is 4: below low for the browser's sort
            lineVars[QStringLiteral("SharedPriorityV")] =
                QString::number(file->upPriority() == kPrVeryLow ? -1 : int(file->upPriority()));
            lineVars[QStringLiteral("SharedSizeV")] = QString::number(file->fileSize());
            lineVars[QStringLiteral("SharedTransferredV")] = QString::number(file->statistic.transferred());
            // For Copy ED2K Link. A data attribute, so the name never lands in a
            // script literal, and the core's own builder encodes it.
            // With our own IP as source when reachable (MFC WebServer.cpp:2840-2843).
            ED2KFileLink link;
            link.name = file->fileName();
            link.size = file->fileSize();
            std::memcpy(link.hash.data(), file->fileHash(), link.hash.size());
            link.hostnameSources = ownIpLinkSourceHints();
            lineVars[QStringLiteral("SharedED2kLink")] =
                htmlText(link.toLink({.sources = !link.hostnameSources.empty()}));
            sharedLines += WebTemplateEngine::substitute(lineTmpl, lineVars);
        });
    }

    vars[QStringLiteral("SharedFilesList")] = sharedLines;
    vars[QStringLiteral("StreamToken")] = mintPageStreamToken(sessionId);   // Preview menu item
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("SHARED_LIST")), vars);
}

QString WebServer::buildStatisticsPage()
{
    QHash<QString, QString> vars;
    if (m_statistics) {
        vars[QStringLiteral("SpeedDown")] = QString::number(m_statistics->rateDown(), 'f', 1);
        vars[QStringLiteral("SpeedUp")] = QString::number(m_statistics->rateUp(), 'f', 1);
        vars[QStringLiteral("MaxSpeedDown")] = QString::number(m_statistics->maxDown(), 'f', 1);
        vars[QStringLiteral("MaxSpeedUp")] = QString::number(m_statistics->maxUp(), 'f', 1);
        vars[QStringLiteral("SessionReceived")] = formatByteSize(m_statistics->sessionReceivedBytes());
        vars[QStringLiteral("SessionSent")] = formatByteSize(m_statistics->sessionSentBytes());
        vars[QStringLiteral("Reconnects")] = QString::number(m_statistics->reconnects());
        vars[QStringLiteral("Uptime")] = formatDuration(std::chrono::seconds(m_statistics->uptimeSecs()));
    }
    // free space per network's default save folder (#165)
    QString rows;
    for (const SaveFolderSpace& f : saveFolderSpace()) {
        QString label;
        if (f.key == QLatin1StringView("incoming"))
            label = tr("Incoming (eD2K)");
        else if (f.key == QLatin1StringView("torrent"))
            label = tr("Torrents");
        else if (f.key == QLatin1StringView("usenet"))
            label = tr("Usenet");
        else
            label = tr("Hoster");
        rows += QStringLiteral("<tr><td class=\"pref-row\">%1</td><td class=\"pref-row\">%2 &nbsp;<small>%3</small></td></tr>\n")
                    .arg(htmlText(label), f.free ? formatByteSize(*f.free) : QStringLiteral("?"), htmlText(f.path));
    }
    vars[QStringLiteral("SaveFolderSpaceRows")] = rows;
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("STATS")), vars);
}

namespace {

/// Sample window the page shows — MFC's WEB_GRAPH_WIDTH (srchybrid/WebServer.h:8).
/// Core keeps 1024 samples, so the newest 500 are handed over.
constexpr size_t kWebGraphWidth = 500;

/// SVG viewBox the shipped template draws into. The width matches the sample window
/// one-to-one; the height is MFC's WEB_GRAPH_HEIGHT.
constexpr int kGraphViewWidth  = 500;
constexpr int kGraphViewHeight = 120;

/// One series as the template sees it.
struct GraphSeries {
    QString csv;      ///< comma-separated values, oldest first (MFC's variable)
    QString points;   ///< "x,y x,y …" for an SVG <polyline>
};

/// @param csvScale factor from @p values into the units the CSV variable carries —
///                 1024 for the rates, which MFC writes in bytes/s.
/// @param maxValue full-scale value for the Y axis, in the units of @p values.
GraphSeries buildSeries(const std::vector<double>& values, double maxValue,
                        double csvScale, int viewW, int viewH)
{
    GraphSeries out;
    if (values.empty())
        return out;   // an empty variable, not a stray placeholder

    const double top = maxValue > 0.0 ? maxValue : 1.0;
    const auto count = static_cast<int>(values.size());

    QStringList csv;
    QStringList points;
    csv.reserve(count);
    points.reserve(count);

    for (int i = 0; i < count; ++i) {
        const double value = values[static_cast<size_t>(i)];
        csv << QString::number(static_cast<uint64>(std::max(0.0, value) * csvScale));

        // A short history still spans the full width, so the page reads the same
        // whether the daemon started a minute or an hour ago.
        const double x = count > 1 ? (i * static_cast<double>(viewW - 1)) / (count - 1)
                                   : 0.0;
        const double y = viewH - std::clamp(value / top, 0.0, 1.0) * viewH;
        points << QStringLiteral("%1,%2").arg(QString::number(x, 'f', 1),
                                              QString::number(y, 'f', 1));
    }

    out.csv = csv.join(u',');
    out.points = points.join(u' ');
    return out;
}

} // namespace

QHash<QString, QString> WebServer::graphVars(const std::vector<StatsGraphSample>& samples,
                                             uint32 maxDown, uint32 maxUp, uint32 maxConn,
                                             int viewW, int viewH)
{
    std::vector<double> down;
    std::vector<double> up;
    std::vector<double> conn;
    down.reserve(samples.size());
    up.reserve(samples.size());
    conn.reserve(samples.size());
    for (const StatsGraphSample& s : samples) {
        // The three values MFC pushes into its web ring: the current rates and the
        // active connection count (srchybrid/StatisticsDlg.cpp:600-607).
        down.push_back(s.downCurrent);
        up.push_back(s.upCurrent);
        conn.push_back(s.connActive);
    }

    // The rates are KB/s here; MFC's CSV is bytes/s, so it multiplies by 1024
    // (srchybrid/WebServer.cpp:3038-3043). Connections are a plain count.
    const GraphSeries downSeries = buildSeries(down, maxDown, 1024.0, viewW, viewH);
    const GraphSeries upSeries   = buildSeries(up, maxUp, 1024.0, viewW, viewH);
    const GraphSeries connSeries = buildSeries(conn, maxConn, 1.0, viewW, viewH);

    QHash<QString, QString> vars;
    vars[QStringLiteral("GraphDownload")]       = downSeries.csv;
    vars[QStringLiteral("GraphUpload")]         = upSeries.csv;
    vars[QStringLiteral("GraphConnections")]    = connSeries.csv;
    vars[QStringLiteral("GraphDownloadPts")]    = downSeries.points;
    vars[QStringLiteral("GraphUploadPts")]      = upSeries.points;
    vars[QStringLiteral("GraphConnectionsPts")] = connSeries.points;
    vars[QStringLiteral("MaxDownload")]         = QString::number(maxDown);
    vars[QStringLiteral("MaxUpload")]           = QString::number(maxUp);
    vars[QStringLiteral("MaxConnections")]      = QString::number(maxConn);
    return vars;
}

QString WebServer::buildGraphsPage()
{
    std::vector<StatsGraphSample> samples;
    if (m_statsHistory) {
        samples = m_statsHistory->statsSince(0);
        if (samples.size() > kWebGraphWidth)
            samples.erase(samples.begin(), samples.end() - kWebGraphWidth);
    }

    // MFC pads its axis maxima the same way, so a trace at the limit still has air
    // above it (srchybrid/WebServer.cpp:3053-3059).
    const uint32 maxDown = (m_preferences ? m_preferences->maxGraphDownloadRate() : 0) + 4;
    const uint32 maxUp   = (m_preferences ? m_preferences->maxGraphUploadRate() : 0) + 4;
    const uint32 maxConn = (m_preferences ? m_preferences->maxConnections() : 0) + 20;

    // The desktop graphs' palette is GUI-only state in uistate.yml — the daemon cannot
    // see it, so the template paints in eMule's factory colours instead.
    QHash<QString, QString> vars =
        graphVars(samples, maxDown, maxUp, maxConn, kGraphViewWidth, kGraphViewHeight);

    const uint32 interval = m_preferences ? m_preferences->graphsUpdateSec() : 0;
    vars[QStringLiteral("ScaleTime")] = formatDuration(
        std::chrono::seconds(static_cast<int64_t>(interval > 0 ? interval : 3)
                             * static_cast<int64_t>(kWebGraphWidth)));

    vars[QStringLiteral("TxtDownload")]    = htmlText(tr("Downloads"));
    vars[QStringLiteral("TxtUpload")]      = htmlText(tr("Uploads"));
    vars[QStringLiteral("TxtConnections")] = htmlText(tr("Active Connections"));
    vars[QStringLiteral("TxtTime")]        = htmlText(tr("Time"));
    vars[QStringLiteral("KByteSec")]       = htmlText(tr("KB/s"));

    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("GRAPHS")), vars);
}

QString WebServer::buildPreferencesPage(bool isAdmin)
{
    QHash<QString, QString> vars;
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    vars[QStringLiteral("PrefsNotice")] = notices().prefs.isEmpty() ? QString()
        : QStringLiteral("<p%1>%2</p>").arg(notices().prefsFailed ? QStringLiteral(" class=\"failed\"") : QString(),
                                            htmlText(std::exchange(notices().prefs, {})));
    if (m_preferences) {
        vars[QStringLiteral("Nick")] = htmlText(m_preferences->nick());
        vars[QStringLiteral("MaxUpload")] = QString::number(m_preferences->configuredMaxUpload());
        vars[QStringLiteral("MaxDownload")] = QString::number(m_preferences->configuredMaxDownload());
        vars[QStringLiteral("Port")] = QString::number(m_preferences->port());
        vars[QStringLiteral("UDPPort")] = QString::number(m_preferences->udpPort());
    }
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("PREFERENCES")), vars);
}

QString WebServer::buildServerInfoPage()
{
    QHash<QString, QString> vars;

    QString info;
    if (m_serverConnect && m_serverConnect->isConnected()) {
        if (const Server* srv = m_serverConnect->currentServer()) {
            // One arg() per line: a server name holding "%2" has to stay text.
            info += tr("Connected to: %1 (%2:%3)")
                        .arg(srv->name(), srv->bracketedAddress(), QString::number(srv->port()))
                    + QLatin1Char('\n');
            info += tr("Client ID: %1 (%2)")
                        .arg(QString::number(m_serverConnect->clientID()),
                             m_serverConnect->isLowID() ? tr("LowID") : tr("HighID"))
                    + QLatin1Char('\n');
            info += tr("Users: %1 | Files: %2")
                        .arg(QString::number(srv->users()), QString::number(srv->files()))
                    + QLatin1Char('\n');
            if (!srv->description().isEmpty())
                info += tr("Description: %1").arg(srv->description()) + QLatin1Char('\n');
            if (srv->ping() > 0)
                info += tr("Ping: %1 ms").arg(QString::number(srv->ping())) + QLatin1Char('\n');
        }
    } else {
        info = m_serverConnect && m_serverConnect->isConnecting()
            ? tr("Connecting...")
            : tr("Not connected to any server");
    }
    // Server-supplied text, into a <pre>.
    vars[QStringLiteral("ServerInfo")] = htmlText(info);

    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("SERVERINFO")), vars);
}

QString WebServer::buildLogPage()
{
    QHash<QString, QString> vars;
    // Log lines quote peers, servers and file names.
    vars[QStringLiteral("Log")] = htmlText(m_logProvider ? m_logProvider(false) : QString());
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("LOG")), vars);
}

QString WebServer::buildDebugLogPage()
{
    QHash<QString, QString> vars;
    vars[QStringLiteral("DebugLog")] = htmlText(m_logProvider ? m_logProvider(true) : QString());
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("DEBUGLOG")), vars);
}

QString WebServer::buildKadPage(const QString& /*sessionId*/)
{
    QHash<QString, QString> vars;

    QString kadStatus;
    if (auto* kadInst = kad::Kademlia::instance()) {
        if (kadInst->isRunning())
            kadStatus = tr("Running");
        else
            kadStatus = tr("Disconnected");
    } else {
        kadStatus = tr("Not available");
    }
    vars[QStringLiteral("KadStatus")] = htmlText(kadStatus);

    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("KADDLG")), vars);
}

QString WebServer::buildMyInfoPage()
{
    QHash<QString, QString> vars;
    if (m_preferences) {
        vars[QStringLiteral("Nick")] = htmlText(m_preferences->nick());
    }
    return WebTemplateEngine::substitute(
        m_templateEngine->section(QStringLiteral("MYINFO")), vars);
}

// ---------------------------------------------------------------------------
// Torrents and Hoster pages, meta-row grabs — web page only, no REST routes
// ---------------------------------------------------------------------------

namespace {

/// "12.3" for a percentage bar.
QString percentText(qint64 done, qint64 size)
{
    const double pct = size > 0 ? 100.0 * double(qBound<qint64>(0, done, size)) / double(size) : 0.0;
    return QString::number(pct, 'f', 1);
}

QString speedText(qint64 bytesPerSec)
{
    return bytesPerSec > 0 ? formatByteRate(double(bytesPerSec)) : QString();
}

/// A GetTorrents row's state, as words (bt::BtState values).
QString torrentStatusName(const QCborMap& row)
{
    if (const QString error = row.value(QStringLiteral("error")).toString(); !error.isEmpty())
        return WebServer::tr("Error: %1").arg(error);
    if (row.value(QStringLiteral("paused")).toBool())
        return WebServer::tr("Paused");
    switch (row.value(QStringLiteral("state")).toInteger()) {
    case 0: return WebServer::tr("Queued");
    case 1:
    case 6: return WebServer::tr("Checking");
    case 2: return WebServer::tr("Downloading metadata");
    case 3: return WebServer::tr("Downloading");
    case 4: return WebServer::tr("Finished");
    case 5: return WebServer::tr("Seeding");
    case 7: return WebServer::tr("Paused");
    case 8: return WebServer::tr("Error");
    case 9: return WebServer::tr("Moving");
    default: return {};
    }
}

/// A torrent file's priority, the Qt Files tab's words.
QString torrentFilePriorityText(int priority)
{
    if (priority <= 0)
        return WebServer::tr("Skip");
    if (priority <= 2)
        return WebServer::tr("Low");
    if (priority <= 4)
        return WebServer::tr("Normal");
    if (priority <= 6)
        return WebServer::tr("High");
    return WebServer::tr("Maximum");
}

/// Share of a file's pieces peers have, qBittorrent style; below 0 = N/A (seeding).
QString torrentAvailabilityText(double availability)
{
    if (availability < 0)
        return WebServer::tr("N/A");
    if (availability >= 1.0)
        return QStringLiteral("100%");
    return QString::number(100.0 * availability, 'f', 1) + QLatin1Char('%');
}

/// A GetHosterItems row's state, as words (Ed3kHosterJoin::State values).
QString hosterStatusName(int state)
{
    switch (state) {
    case 0: return WebServer::tr("Matching");
    case 1: return WebServer::tr("Looking up");
    case 2: return WebServer::tr("Checking");
    case 3: return WebServer::tr("Queued");
    case 4: return WebServer::tr("Waiting");
    case 5: return WebServer::tr("Downloading");
    case 6: return WebServer::tr("Puzzle");
    case 7: return WebServer::tr("Paused");
    case 8: return WebServer::tr("Complete");
    case 9: return WebServer::tr("Gone");
    case 10: return WebServer::tr("Needs you");
    case 11: return WebServer::tr("No resolver");
    case 12: return WebServer::tr("Failed");
    default: return {};
    }
}

/// JD's Priority (-3..3) as words; the Qt window's.
QString hosterPriorityName(int priority)
{
    switch (priority) {
    case 3: return WebServer::tr("Highest");
    case 2: return WebServer::tr("Higher");
    case 1: return WebServer::tr("High");
    case -1: return WebServer::tr("Low");
    case -2: return WebServer::tr("Lower");
    case -3: return WebServer::tr("Lowest");
    default: return WebServer::tr("Default");
    }
}

/// A proxy's state of GetHosterProxyBuy.
QString proxyStateName(const QString& state, qint64 resumeAt)
{
    if (state == u"turn")
        return WebServer::tr("Sending");
    if (state == u"queued")
        return WebServer::tr("Queued");
    if (state == u"checking")
        return WebServer::tr("Checking");
    if (state == u"connected")
        return WebServer::tr("Connected");
    if (state == u"waiting")
        return WebServer::tr("Waiting until %1")
            .arg(QLocale().toString(QDateTime::fromSecsSinceEpoch(resumeAt), QLocale::ShortFormat));
    if (state == u"dropped")
        return WebServer::tr("Dropped");
    return WebServer::tr("Not connected");
}

[[nodiscard]] QString noticeHtml(QString& notice, bool failed)
{
    return notice.isEmpty() ? QString()
        : QStringLiteral("<p%1>%2</p>").arg(failed ? QStringLiteral(" class=\"failed\"") : QString(),
                                            htmlText(std::exchange(notice, {})));
}

/// Non-empty lines of a pasted list.
[[nodiscard]] QStringList pastedLines(const QUrlQuery& form)
{
    QStringList out;
    const QString text = form.queryItemValue(QStringLiteral("links"), QUrl::FullyDecoded);
    for (const QString& line : text.split(QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts))
        if (const QString t = line.trimmed(); !t.isEmpty())
            out << t;
    return out;
}

} // namespace

QString WebServer::buildTorrentsPage(bool isAdmin, const QString& sessionId, const QUrlQuery& query)
{
    if (!m_torrentBackend || !m_torrentBackend->running())
        return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("TORRENTS_UNAVAILABLE")));

    QList<QCborMap> rows;
    for (const QCborValue& v : m_torrentBackend->torrents())
        rows.append(v.toMap());
    std::ranges::sort(rows, [](const QCborMap& a, const QCborMap& b) {
        return a.value(QStringLiteral("name")).toString().compare(b.value(QStringLiteral("name")).toString(),
                                                                Qt::CaseInsensitive) < 0;
    });

    const QString token = mintPageStreamToken(sessionId);
    // expanded rows; as many as the page's script sends
    constexpr qsizetype kMaxOpen = 100;
    const QStringList openIds = query.allQueryItemValues(QStringLiteral("open"), QUrl::FullyDecoded).mid(0, kMaxOpen);
    const QString lineTmpl = m_templateEngine->section(QStringLiteral("TORRENT_LINE"));
    QString lines;
    qint64 down = 0, up = 0;
    for (const QCborMap& r : std::as_const(rows)) {
        const qint64 size = r.value(QStringLiteral("size")).toInteger();
        const qint64 downloaded = r.value(QStringLiteral("downloaded")).toInteger();
        const qint64 uploaded = r.value(QStringLiteral("uploaded")).toInteger();
        down += r.value(QStringLiteral("rateDown")).toInteger();
        up += r.value(QStringLiteral("rateUp")).toInteger();
        QHash<QString, QString> v;
        const QString id = r.value(QStringLiteral("id")).toString();
        const bool multiFile = r.value(QStringLiteral("numFiles")).toInteger() > 1;
        v[QStringLiteral("TorrentId")] = htmlText(id);
        v[QStringLiteral("TorrentIdUrl")] = htmlText(QString::fromLatin1(QUrl::toPercentEncoding(id)));
        v[QStringLiteral("TorrentGroup")] = multiFile ? htmlText(id) : QString();
        v[QStringLiteral("TorrentTreeOff")] = multiFile ? QString() : QStringLiteral("disabled");
        v[QStringLiteral("TorrentName")] = htmlText(r.value(QStringLiteral("name")).toString());
        v[QStringLiteral("TorrentTitle")] = htmlText(r.value(QStringLiteral("savePath")).toString());
        v[QStringLiteral("TorrentSize")] = size > 0 ? formatByteSize(size) : QString();
        v[QStringLiteral("TorrentPercent")] = percentText(r.value(QStringLiteral("done")).toInteger(), size);
        v[QStringLiteral("TorrentStatus")] = htmlText(torrentStatusName(r));
        // the filter's: one word per state, the error text left out
        {
            const bool err = !r.value(QStringLiteral("error")).toString().isEmpty();
            const bool paused = r.value(QStringLiteral("paused")).toBool();
            const auto state = r.value(QStringLiteral("state")).toInteger();
            const QString key = err ? QStringLiteral("error")
                : paused ? QStringLiteral("paused")
                : state == 5 ? QStringLiteral("seeding")
                : state == 4 ? QStringLiteral("complete")
                : state == 2 || state == 3 ? QStringLiteral("downloading")
                : state == 1 || state == 6 ? QStringLiteral("hashing")
                : QStringLiteral("waiting");
            v[QStringLiteral("TorrentStatusKey")] = key;
            v[QStringLiteral("TorrentStatusName")] = htmlText(err ? tr("Error") : torrentStatusName(r));
        }
        v[QStringLiteral("TorrentDown")] = speedText(r.value(QStringLiteral("rateDown")).toInteger());
        v[QStringLiteral("TorrentUp")] = speedText(r.value(QStringLiteral("rateUp")).toInteger());
        {
            const auto state = r.value(QStringLiteral("state")).toInteger();
            const bool finished = state == 4 || state == 5;
            const qint64 eta = r.value(QStringLiteral("paused")).toBool() ? -1 : r.value(QStringLiteral("eta")).toInteger(-1);
            v[QStringLiteral("TorrentRemaining")] =
                finished || size <= 0 ? QString()
                                      : formatRemaining(eta, size - r.value(QStringLiteral("done")).toInteger());
        }
        v[QStringLiteral("TorrentSeeds")] = QStringLiteral("%1 (%2)").arg(argStr(r.value(QStringLiteral("seeds")).toInteger()),
                                                     argStr(r.value(QStringLiteral("seedsTotal")).toInteger()));
        v[QStringLiteral("TorrentPeers")] = QStringLiteral("%1 (%2)").arg(argStr(r.value(QStringLiteral("peers")).toInteger()),
                                                     argStr(r.value(QStringLiteral("peersTotal")).toInteger()));
        const double ratio = shareRatio(uploaded, downloaded, r.value(QStringLiteral("haveBytes")).toInteger());
        v[QStringLiteral("TorrentRatio")] = ratio == kShareRatioInfinite ? QStringLiteral("∞")
                                            : ratio < 0                  ? QString()
                                                                         : QString::number(ratio, 'f', 2);
        lines += WebTemplateEngine::substitute(lineTmpl, v);
        if (multiFile && openIds.contains(id))
            lines += torrentFileLines(id, token, QStringLiteral("TORRENT_TREE_"));
    }

    QHash<QString, QString> vars;
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    vars[QStringLiteral("TorrentNotice")] = noticeHtml(notices().torrent, notices().torrentFailed);
    vars[QStringLiteral("TorrentSummary")] = htmlText(
        tr("%n torrent(s)", nullptr, int(rows.size())) + QStringLiteral(" — ")
        + tr("Down: %1, up: %2").arg(formatByteRate(double(down)), formatByteRate(double(up))));
    vars[QStringLiteral("TorrentLines")] = lines;
    vars[QStringLiteral("StreamToken")] = token;
    vars[QStringLiteral("TorrentFiles")] =
        buildTorrentFiles(query.queryItemValue(QStringLiteral("id"), QUrl::FullyDecoded), token);
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("TORRENTS")), vars);
}

QString WebServer::buildHosterPage(bool isAdmin, const QUrlQuery& query)
{
    if (!m_hosterBackend || !m_hosterBackend->available())
        return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("HOSTER_UNAVAILABLE")));

    const QCborArray items = m_hosterBackend->items();
    QString lines;
    qint64 rate = 0;
    // a package stands where its first item is
    QHash<qint64, QList<QCborMap>> packages;
    for (const QCborValue& item : items) {
        const QCborMap r = item.toMap();
        rate += r.value(QStringLiteral("speed")).toInteger();
        if (const qint64 pkg = r.value(QStringLiteral("packageId")).toInteger(); pkg != 0)
            packages[pkg].append(r);
    }
    for (const QCborValue& item : items) {
        const QCborMap r = item.toMap();
        const qint64 pkg = r.value(QStringLiteral("packageId")).toInteger();
        if (pkg == 0) {
            lines += hosterLine(r, 0);
            continue;
        }
        const QList<QCborMap> members = packages.take(pkg);
        if (members.isEmpty())
            continue;   // listed with the first one
        lines += hosterPackageLine(pkg, members);
        for (const QCborMap& m : members)
            lines += hosterLine(m, pkg);
    }

    QHash<QString, QString> vars;
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    vars[QStringLiteral("HosterNotice")] = noticeHtml(notices().hoster, notices().hosterFailed);
    vars[QStringLiteral("HosterSummary")] = htmlText(
        tr("%n download(s)", nullptr, int(items.size())) + QStringLiteral(" — ") + formatByteRate(double(rate)));
    vars[QStringLiteral("HosterLines")] = lines;
    vars[QStringLiteral("HosterProxies")] = buildHosterProxies(query.queryItemValue(QStringLiteral("id")), items);
    vars[QStringLiteral("ProxyCache")] = buildProxyCache(isAdmin);
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("HOSTER")), vars);
}

QString WebServer::hosterLine(const QCborMap& r, qint64 packageId) const
{
    QString name = r.value(QStringLiteral("name")).toString();
    if (name.isEmpty())
        name = r.value(QStringLiteral("url")).toString();
    const qint64 size = r.value(QStringLiteral("size")).toInteger();
    QHash<QString, QString> v;
    v[QStringLiteral("HosterId")] = QString::number(r.value(QStringLiteral("id")).toInteger());
    v[QStringLiteral("HosterName")] = htmlText(name);
    // came through proxies: a link to their list
    const bool hadProxy = r.value(QStringLiteral("hadProxy")).toBool();
    const bool unverified = r.value(QStringLiteral("unverified")).toBool();
    v[QStringLiteral("HosterProxyOff")] = hadProxy ? QString() : QStringLiteral("hidden");
    v[QStringLiteral("HosterPrivate")] = linkLooksPrivate(r.value(QStringLiteral("url")).toString())
        ? QStringLiteral("1") : QStringLiteral("0");
    v[QStringLiteral("HosterMark")] = unverified ? htmlText(tr("Not verified"))
        : r.value(QStringLiteral("viaProxy")).toBool() ? htmlText(tr("Via credit proxy")) : QString();
    v[QStringLiteral("HosterMarkTitle")] = unverified
        ? htmlText(tr("Nothing independent confirms the file yet, so it is not shared.")) : QString();
    v[QStringLiteral("HosterUrl")] = htmlText(r.value(QStringLiteral("url")).toString());
    v[QStringLiteral("HosterHost")] = htmlText(r.value(QStringLiteral("host")).toString());
    v[QStringLiteral("HosterPackage")] = htmlText(r.value(QStringLiteral("package")).toString());
    v[QStringLiteral("HosterIn")] = packageId != 0 ? QString::number(packageId) : QString();
    v[QStringLiteral("HosterFileType")] = webFileTypeToken(name);
    v[QStringLiteral("HosterRowClass")] = packageId != 0 ? QStringLiteral("tree-child") : QString();
    v[QStringLiteral("HosterRowHidden")] = packageId != 0 ? QStringLiteral("hidden") : QString();   // starts collapsed
    v[QStringLiteral("HosterSize")] = size > 0 ? formatByteSize(size) : QString();
    // its disk unplugged
    const QString missing = r.value(QStringLiteral("missing")).toString();
    v[QStringLiteral("HosterPercent")] = percentText(missing.isEmpty() ? r.value(QStringLiteral("done")).toInteger() : 0, size);
    v[QStringLiteral("HosterSpeed")] = speedText(r.value(QStringLiteral("speed")).toInteger());
    {
        const qint64 left = size - r.value(QStringLiteral("done")).toInteger();
        const bool complete = r.value(QStringLiteral("state")).toInteger() == 8;
        v[QStringLiteral("HosterRemaining")] =
            complete || left <= 0 || !missing.isEmpty()
                ? QString()
                : formatRemaining(etaSeconds(left, r.value(QStringLiteral("speed")).toInteger()), left);
    }
    {
        const int own = int(r.value(QStringLiteral("priority")).toInteger());
        const int pkgPrio = int(r.value(QStringLiteral("packagePriority")).toInteger());
        v[QStringLiteral("HosterPriority")] = own != 0 ? htmlText(hosterPriorityName(own)) : QString();
        v[QStringLiteral("HosterPriorityTitle")] = own == 0 && pkgPrio != 0
            ? htmlText(tr("Follows its package: %1").arg(hosterPriorityName(pkgPrio))) : QString();
    }
    v[QStringLiteral("HosterStatus")] = htmlText(hosterStatusName(int(r.value(QStringLiteral("state")).toInteger())));
    v[QStringLiteral("HosterStatusKey")] = QStringLiteral("s%1").arg(r.value(QStringLiteral("state")).toInteger());
    // technical, not localized: what the GUI words from the reason
    v[QStringLiteral("HosterStatusTitle")] = htmlText(r.value(QStringLiteral("reasonArg")).toString());
    if (!missing.isEmpty()) {
        v[QStringLiteral("HosterStatus")] = htmlText(tr("Files missing"));
        v[QStringLiteral("HosterStatusKey")] = QStringLiteral("s12");   // as failed
        v[QStringLiteral("HosterStatusTitle")] = htmlText(missing);
    }
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("HOSTER_LINE")), v);
}

QString WebServer::hosterPackageLine(qint64 packageId, const QList<QCborMap>& items) const
{
    // the Qt window's sums (HosterPanel::updatePackage)
    constexpr int kDownloading = 5, kComplete = 8;
    qint64 size = 0, done = 0, speed = 0, left = 0;
    int complete = 0;
    int missing = 0;   // their disk unplugged
    bool downloading = false;
    QStringList hosts;
    for (const QCborMap& r : items) {
        const qint64 itemSize = r.value(QStringLiteral("size")).toInteger();
        const auto state = r.value(QStringLiteral("state")).toInteger();
        const bool gone = !r.value(QStringLiteral("missing")).toString().isEmpty();
        const qint64 itemDone = gone ? 0 : state == kComplete ? itemSize : r.value(QStringLiteral("done")).toInteger();
        size += itemSize;
        done += itemDone;
        left += gone ? 0 : itemSize - itemDone;
        missing += gone ? 1 : 0;
        speed += r.value(QStringLiteral("speed")).toInteger();
        complete += state == kComplete && !gone ? 1 : 0;
        downloading = downloading || state == kDownloading;
        if (const QString host = r.value(QStringLiteral("host")).toString(); !host.isEmpty() && !hosts.contains(host))
            hosts << host;
    }
    const bool whole = complete == int(items.size());
    QString name = items.constFirst().value(QStringLiteral("package")).toString();
    if (name.isEmpty())
        name = items.constFirst().value(QStringLiteral("nodeName")).toString();
    QString status = whole ? hosterStatusName(kComplete) : tr("%1 of %2 complete").arg(complete).arg(items.size());
    if (downloading)
        status = hosterStatusName(kDownloading) + QStringLiteral(", ") + status;
    if (missing > 0)
        status = tr("Files missing") + QStringLiteral(", ") + status;
    const QString hostText = htmlText(hosts.join(QStringLiteral(", ")));

    QHash<QString, QString> v;
    v[QStringLiteral("HosterPackageId")] = QString::number(packageId);
    v[QStringLiteral("HosterPackage")] = htmlText(name);
    v[QStringLiteral("HosterHost")] = hostText;
    v[QStringLiteral("HosterSize")] = size > 0 ? formatByteSize(size) : QString();
    v[QStringLiteral("HosterPercent")] = whole ? QStringLiteral("100.0") : percentText(done, size);
    v[QStringLiteral("HosterSpeed")] = speedText(speed);
    v[QStringLiteral("HosterRemaining")] =
        whole || left <= 0 || missing == int(items.size()) ? QString() : formatRemaining(etaSeconds(left, speed), left);
    v[QStringLiteral("HosterStatus")] = htmlText(status);
    const int prio = int(items.constFirst().value(QStringLiteral("packagePriority")).toInteger());
    v[QStringLiteral("HosterPriority")] = prio != 0 ? htmlText(hosterPriorityName(prio)) : QString();
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("HOSTER_PACKAGE_LINE")), v);
}

QString WebServer::buildHosterProxies(const QString& id, const QCborArray& items)
{
    bool isNumber = false;
    const quint32 itemId = id.toUInt(&isNumber);
    if (!isNumber)
        return {};
    const auto info = m_hosterBackend->proxyBuy(itemId);
    if (!info)
        return {};
    QString name;
    for (const QCborValue& v : items)
        if (v.toMap().value(QStringLiteral("id")).toInteger() == qint64(itemId))
            name = v.toMap().value(QStringLiteral("name")).toString();
    const auto credits = [](qint64 micro) { return tr("%1 credits").arg(creditsNumber(micro)); };
    const QString lineTmpl = m_templateEngine->section(QStringLiteral("HOSTER_PROXY_LINE"));
    QString lines;
    for (const QCborValue& v : info->value(QStringLiteral("proxies")).toArray()) {
        const QCborMap p = v.toMap();
        const QString node = p.value(QStringLiteral("node")).toString();
        const qint64 price = p.value(QStringLiteral("price")).toInteger();
        QHash<QString, QString> h;
        h[QStringLiteral("ProxyNode")] = htmlText(node.left(8));
        const QString host = p.value(QStringLiteral("host")).toString();
        h[QStringLiteral("ProxyNodeTitle")] = htmlText(host.isEmpty() ? node : node + QStringLiteral(" - ") + host);
        h[QStringLiteral("ProxyState")] = htmlText(proxyStateName(p.value(QStringLiteral("state")).toString(),
                                                                  p.value(QStringLiteral("resumeAt")).toInteger()));
        h[QStringLiteral("ProxyNote")] = htmlText(p.value(QStringLiteral("note")).toString());
        h[QStringLiteral("ProxyPieces")] = QString::number(p.value(QStringLiteral("pieces")).toInteger());
        h[QStringLiteral("ProxyFloor")] = htmlText(credits(p.value(QStringLiteral("floor")).toInteger()));
        h[QStringLiteral("ProxyPrice")] = price > 0 ? htmlText(credits(price)) : QString();
        h[QStringLiteral("ProxyPaid")] = htmlText(credits(p.value(QStringLiteral("paid")).toInteger()));
        h[QStringLiteral("ProxyCompared")] = htmlText(p.value(QStringLiteral("ownSampled")).toBool() ? tr("Own account")
            : p.value(QStringLiteral("sampled")).toBool() ? tr("Yes") : tr("No"));
        lines += WebTemplateEngine::substitute(lineTmpl, h);
    }
    QHash<QString, QString> vars;
    vars[QStringLiteral("ProxyItemName")] = htmlText(name);
    QString summary = tr("Paid for this file: %1. Paid to proxies today: %2.")
                          .arg(credits(info->value(QStringLiteral("spent")).toInteger()),
                               credits(info->value(QStringLiteral("spentToday")).toInteger()));
    if (const qint64 n = info->value(QStringLiteral("ownChecked")).toInteger(); n > 0)
        summary += QLatin1Char(' ') + tr("%n piece(s) checked with your own account.", nullptr, int(n));
    if (info->value(QStringLiteral("kadOnly")).toBool())
        summary += QLatin1Char(' ') + tr("Only Kad records say that its links are the same file.");
    vars[QStringLiteral("ProxySummary")] = htmlText(summary);
    vars[QStringLiteral("ProxyLines")] = lines;
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("HOSTER_PROXIES")), vars);
}

QString WebServer::buildProxyCache(bool isAdmin)
{
    const QCborMap cache = m_hosterBackend->proxyCache();
    const QCborArray rows = cache.value(QStringLiteral("rows")).toArray();
    if (rows.isEmpty() && !cache.value(QStringLiteral("running")).toBool())
        return {};
    const QString lineTmpl = m_templateEngine->section(QStringLiteral("PROXY_CACHE_LINE"));
    const auto time = [](qint64 secs) {
        return secs > 0 ? QLocale().toString(QDateTime::fromSecsSinceEpoch(secs), QLocale::ShortFormat) : QString();
    };
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QString lines;
    for (const QCborValue& v : rows) {
        const QCborMap b = v.toMap();
        const qint64 size = b.value(QStringLiteral("size")).toInteger();
        const qint64 pinned = b.value(QStringLiteral("pinnedUntil")).toInteger();
        QHash<QString, QString> h;
        h[QStringLiteral("CacheId")] = htmlText(b.value(QStringLiteral("link")).toString() + QLatin1Char(':') + QString::number(size));
        h[QStringLiteral("CacheName")] = htmlText(b.value(QStringLiteral("name")).toString());
        h[QStringLiteral("CacheHost")] = htmlText(b.value(QStringLiteral("host")).toString());
        h[QStringLiteral("CacheSize")] = formatByteSize(size);
        h[QStringLiteral("CachePercent")] = percentText(b.value(QStringLiteral("have")).toInteger(),
                                                        b.value(QStringLiteral("total")).toInteger());
        h[QStringLiteral("CacheLastUse")] = htmlText(time(b.value(QStringLiteral("lastUse")).toInteger()));
        h[QStringLiteral("CachePinned")] = pinned > now ? htmlText(time(pinned)) : QString();
        h[QStringLiteral("CacheSeeded")] = b.value(QStringLiteral("seed")).toBool() && b.value(QStringLiteral("whole")).toBool()
            ? htmlText(tr("Yes")) : htmlText(tr("No"));
        lines += WebTemplateEngine::substitute(lineTmpl, h);
    }
    QHash<QString, QString> vars;
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    vars[QStringLiteral("CacheSummary")] = htmlText(
        tr("%n file(s)", nullptr, int(rows.size())) + QStringLiteral(" — ")
        + formatByteSize(cache.value(QStringLiteral("used")).toInteger()) + QStringLiteral(" / ")
        + formatByteSize(cache.value(QStringLiteral("cap")).toInteger()));
    vars[QStringLiteral("CacheLines")] = lines;
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("PROXY_CACHE")), vars);
}

void WebServer::webTorrentAction(const QUrlQuery& form, const QList<WebUpload>& uploads)
{
    if (!m_torrentBackend || !m_torrentBackend->running())
        return;
    const QString op = form.queryItemValue(QStringLiteral("op"));
    if (op == QStringLiteral("add")) {
        const bool paused = form.queryItemValue(QStringLiteral("paused")) == QLatin1String("1");
        int added = 0;
        QStringList errors;
        for (const QString& link : pastedLines(form)) {
            const TorrentWebAddResult r = m_torrentBackend->addMagnet(link, {}, paused, 0);
            if (r.outcome == TorrentWebAddOutcome::Added)
                ++added;
            else if (!r.message.isEmpty())
                errors << r.message;
        }
        for (const WebUpload& file : uploads) {
            if (file.field != QLatin1String("torrents"))
                continue;
            const TorrentWebAddResult r = m_torrentBackend->addTorrentFile(file.data, {}, paused, 0);
            if (r.outcome == TorrentWebAddOutcome::Added)
                ++added;
            else
                errors << tr("%1: %2").arg(file.fileName, r.message.isEmpty() ? tr("not added") : r.message);
        }
        notices().torrentFailed = added == 0;
        notices().torrent = tr("%n torrent(s) added", nullptr, added);
        if (!errors.isEmpty())
            notices().torrent += QStringLiteral(" — ") + errors.join(QStringLiteral("; "));
        return;
    }

    const QStringList ids = form.allQueryItemValues(QStringLiteral("ids"), QUrl::FullyDecoded);
    int done = 0;
    for (const QString& id : ids) {
        bool ok = false;
        if (op == QStringLiteral("pause"))
            ok = m_torrentBackend->pause(id);
        else if (op == QStringLiteral("resume"))
            ok = m_torrentBackend->resume(id);
        else if (op == QStringLiteral("recheck"))
            ok = m_torrentBackend->recheck(id);
        else if (op == QStringLiteral("remove") || op == QStringLiteral("delete"))
            ok = m_torrentBackend->remove(id, op == QStringLiteral("delete"));
        done += ok ? 1 : 0;
    }
    if (!ids.isEmpty() && done < ids.size()) {
        notices().torrentFailed = true;
        notices().torrent = tr("%1 of %2 torrent(s) did not take it.").arg(ids.size() - done).arg(ids.size());
    }
}

void WebServer::webHosterAction(const QUrlQuery& form, const QList<WebUpload>& uploads)
{
    if (!m_hosterBackend || !m_hosterBackend->available())
        return;
    const QString op = form.queryItemValue(QStringLiteral("op"));
    if (op == QStringLiteral("add")) {
        QList<WebUpload> containers;
        for (const WebUpload& file : uploads)
            if (file.field == QLatin1String("containers"))
                containers.append(file);
        const QStringList links = pastedLines(form);
        if (links.isEmpty() && containers.isEmpty())
            return;
        notices().hosterFailed = false;
        notices().hoster.clear();
        if (!links.isEmpty()) {
            const int added = m_hosterBackend->addLinks(
                links.join(QLatin1Char('\n')), form.queryItemValue(QStringLiteral("package"), QUrl::FullyDecoded).trimmed(), 0);
            notices().hosterFailed = added == 0;
            notices().hoster = tr("%n download(s) added", nullptr, added);
        }
        if (!containers.isEmpty())
            openWebContainers(containers);
        return;
    }

    if (op == QStringLiteral("priority")) {
        webHosterPriority(form);
        return;
    }
    static const QStringList kOps = {QStringLiteral("pause"), QStringLiteral("resume"), QStringLiteral("retry"),
                                     QStringLiteral("remove"), QStringLiteral("delete"), QStringLiteral("proxy"),
                                     QStringLiteral("proxystop")};
    if (op.startsWith(QLatin1StringView("cache"))) {
        webProxyCacheAction(op, form);
        return;
    }
    if (!kOps.contains(op))
        return;
    const QStringList ids = form.allQueryItemValues(QStringLiteral("ids"));
    if (op.startsWith(QLatin1StringView("proxy"))) {
        const bool on = op == QLatin1StringView("proxy");
        const bool privateOk = form.queryItemValue(QStringLiteral("allowprivate")) == QLatin1StringView("1");
        QHash<QString, bool> privates;
        for (const QCborValue& v : m_hosterBackend->items())
            privates.insert(QString::number(v.toMap().value(QStringLiteral("id")).toInteger()),
                            linkLooksPrivate(v.toMap().value(QStringLiteral("url")).toString()));
        QStringList errors;
        for (const QString& id : ids) {
            if (on && !privateOk && privates.value(id))
                errors << tr("The link may carry your login or session.");
            else if (const QString why = m_hosterBackend->setViaProxy(id.toUInt(), on); !why.isEmpty())
                errors << why;
        }
        if (!errors.isEmpty()) {
            notices().hosterFailed = true;
            notices().hoster = tr("%1 of %2 download(s) did not take it.").arg(errors.size()).arg(ids.size())
                + QLatin1Char(' ') + errors.constFirst();
        }
        return;
    }
    QList<quint32> idList;
    idList.reserve(ids.size());
    for (const QString& id : ids)
        idList << id.toUInt();
    const int done = idList.isEmpty() ? 0 : m_hosterBackend->actionMany(idList, op);
    if (!ids.isEmpty() && done < ids.size()) {
        notices().hosterFailed = true;
        notices().hoster = tr("%1 of %2 download(s) did not take it.").arg(ids.size() - done).arg(ids.size());
    }
}

void WebServer::webHosterPriority(const QUrlQuery& form)
{
    // as the Qt window: a ticked package sets its own priority, not its items'
    bool ok = false;
    const int prio = form.queryItemValue(QStringLiteral("prio")).toInt(&ok);
    if (!ok || prio < -3 || prio > 3)
        return;
    QList<quint32> pkgs;
    for (const QString& id : form.allQueryItemValues(QStringLiteral("pkgs")))
        if (const quint32 p = id.toUInt(); p != 0)
            pkgs << p;
    QHash<quint32, quint32> packageOf;
    for (const QCborValue& v : m_hosterBackend->items())
        packageOf.insert(quint32(v.toMap().value(QStringLiteral("id")).toInteger()),
                         quint32(v.toMap().value(QStringLiteral("packageId")).toInteger()));
    QList<quint32> ids;
    for (const QString& id : form.allQueryItemValues(QStringLiteral("ids")))
        if (const quint32 i = id.toUInt(); i != 0 && !pkgs.contains(packageOf.value(i)))
            ids << i;
    if (pkgs.isEmpty() && ids.isEmpty())
        return;
    const int done = m_hosterBackend->setPriority(pkgs, ids, prio);
    if (done < pkgs.size() + ids.size()) {
        notices().hosterFailed = true;
        notices().hoster = tr("%1 of %2 download(s) did not take it.").arg(pkgs.size() + ids.size() - done).arg(pkgs.size() + ids.size());
    }
}

void WebServer::webProxyCacheAction(const QString& op, const QUrlQuery& form)
{
    using A = HosterWebBackend::CacheAction;
    static const QHash<QString, A> kOps{{QStringLiteral("cacheremove"), A::Remove},
                                        {QStringLiteral("cacheseed"), A::SeedOn},
                                        {QStringLiteral("cacheunseed"), A::SeedOff}};
    const auto action = kOps.constFind(op);
    if (action == kOps.cend())
        return;
    for (const QString& id : form.allQueryItemValues(QStringLiteral("ids"), QUrl::FullyDecoded)) {
        const QString why = m_hosterBackend->proxyCacheAction(*action, id.section(QLatin1Char(':'), 0, 0),
                                                              id.section(QLatin1Char(':'), 1).toLongLong(), {});
        if (!why.isEmpty()) {
            notices().hosterFailed = true;
            notices().hoster = why;
        }
    }
}

void WebServer::openWebContainers(const QList<WebUpload>& containers)
{
    // the resolver answers later; replaced by the first answer
    const QString opening = tr("Opening %n container(s)… refresh to see how it went.", nullptr,
                               int(containers.size()));
    notices().hoster = notices().hoster.isEmpty() ? opening : notices().hoster + QStringLiteral("; ") + opening;
    for (const WebUpload& file : containers) {
        QPointer<WebServer> self(this);
        const QString name = file.fileName;
        m_hosterBackend->openContainer(file.data, name, [self, name, opening, session = m_noticeSession](int added, const QString& error) {
            if (!self)
                return;
            const QString line = added > 0 ? tr("%1: %n link(s) added", nullptr, added).arg(name)
                                           : tr("%1: no links added: %2").arg(name, error);
            if (added <= 0)
                logWarning(QStringLiteral("Web hoster: container \"%1\" gave no links: %2").arg(name, error));
            const auto n = self->m_notices.find(session);
            if (n == self->m_notices.end())
                return;   // its session ended
            QString& notice = n->second.hoster;
            notice.replace(opening, QString());
            if (notice.endsWith(QStringLiteral("; ")))
                notice.chop(2);
            n->second.hosterFailed = n->second.hosterFailed || added <= 0;
            notice = notice.isEmpty() ? line : notice + QStringLiteral("; ") + line;
        });
    }
}

void WebServer::grabWebMetaRows(const QList<std::array<uint8, 16>>& hashes, int category)
{
    if (!m_metaGrabBackend || !m_searchList)
        return;
    // file rows of one release grab it once, together: their hash with the whole-set index
    QList<QList<std::array<uint8, 16>>> picks;
    QHash<QByteArray, qsizetype> releases;
    for (const auto& hash : hashes) {
        std::array<uint8, 16> whole = hash;
        whole[4] = 0xFF;
        whole[5] = 0xFF;
        const auto key = QByteArray(reinterpret_cast<const char*>(whole.data()), 16);
        if (const auto it = releases.constFind(key); it != releases.cend()) {
            picks[*it].append(hash);
        } else {
            releases.insert(key, picks.size());
            picks.append({hash});
        }
    }
    // replaced by the first answer
    const QString fetching = tr("Fetching %n result(s) from the server… refresh to see how it went.", nullptr,
                                int(picks.size()));
    if (notices().search.isEmpty())
        notices().search = fetching;

    for (const auto& rows : std::as_const(picks)) {
        const SearchFile* row = m_searchList->searchFileByHash(rows.front().data(), m_webSearchID);
        const QString name = row ? row->fileName() : QString();
        QPointer<WebServer> self(this);
        m_metaGrabBackend->grab(m_webSearchID, rows, category, [self, name, fetching, session = m_noticeSession](bool ok, const QString& message) {
            if (!self)
                return;
            const QString line = ok ? tr("\"%1\" grabbed").arg(name)
                                    : tr("\"%1\" could not be grabbed: %2").arg(name, message);
            if (!ok)
                logWarning(QStringLiteral("Web search: grab of \"%1\" failed: %2").arg(name, message));
            const auto n = self->m_notices.find(session);
            if (n == self->m_notices.end())
                return;   // its session ended
            QString& notice = n->second.search;
            if (notice == fetching)
                notice.clear();
            n->second.searchFailed = n->second.searchFailed || !ok;
            notice = notice.isEmpty() ? line : notice + QStringLiteral("; ") + line;
        });
    }
}

// ---------------------------------------------------------------------------
// Gzip compression
// ---------------------------------------------------------------------------

QByteArray WebServer::gzipCompress(const QByteArray& data)
{
    // Use qCompress which produces zlib format; strip the 4-byte length prefix
    // and 2-byte zlib header to get raw deflate, then wrap in gzip
    QByteArray compressed = qCompress(data, 6);
    if (compressed.size() < 10)
        return {};

    // qCompress format: 4 bytes BE uncompressed length + zlib stream
    // zlib stream: 2-byte header + deflate data + 4-byte adler32
    // gzip format: 10-byte header + deflate data + 4-byte CRC32 + 4-byte size

    // Extract raw deflate data (skip 4-byte length + 2-byte zlib header, remove 4-byte adler32)
    constexpr qsizetype zlibStart = 4;  // skip qCompress length prefix
    constexpr qsizetype zlibHeaderSize = 2;
    constexpr qsizetype adlerSize = 4;
    constexpr qsizetype deflateStart = zlibStart + zlibHeaderSize;
    const qsizetype deflateSize = compressed.size() - deflateStart - adlerSize;
    if (deflateSize <= 0)
        return {};

    // Build gzip output
    QByteArray gzip;
    gzip.reserve(10 + deflateSize + 8);

    // Gzip header
    gzip.append('\x1f');
    gzip.append('\x8b');
    gzip.append('\x08');  // deflate method
    gzip.append('\x00');  // flags
    gzip.append(4, '\x00');  // timestamp
    gzip.append('\x00');  // extra flags
    gzip.append('\xff');  // OS = unknown

    // Deflate data
    gzip.append(compressed.data() + deflateStart, deflateSize);

    // CRC32 + original size (little-endian)
    quint32 crc = 0;
    // Compute CRC32
    crc = ~crc;
    for (int i = 0; i < data.size(); ++i) {
        crc ^= static_cast<quint8>(data[i]);
        for (int j = 0; j < 8; ++j)
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1)));
    }
    crc = ~crc;

    auto appendLE32 = [&gzip](quint32 val) {
        gzip.append(static_cast<char>(val & 0xFF));
        gzip.append(static_cast<char>((val >> 8) & 0xFF));
        gzip.append(static_cast<char>((val >> 16) & 0xFF));
        gzip.append(static_cast<char>((val >> 24) & 0xFF));
    };

    appendLE32(crc);
    appendLE32(static_cast<quint32>(data.size()));

    return gzip;
}

// ---------------------------------------------------------------------------
// Usenet queue — shared by the REST API and the web UI
//
// Read through UsenetWebBackend, which DaemonApp installs: core may not name the
// Usenet module. Rows are the IPC's own CBOR maps, so all three surfaces share
// one field vocabulary.
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] bool queryFlag(const QString& v)
{
    return v == QLatin1String("1") || v.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0
        || v.compare(QLatin1String("on"), Qt::CaseInsensitive) == 0;
}

/// A form body as QUrlQuery reads it: that class leaves '+' alone.
[[nodiscard]] QUrlQuery formBody(const QByteArray& body)
{
    return QUrlQuery(QString::fromUtf8(body).replace(QLatin1Char('+'), QStringLiteral("%20")));
}

/// 409 is a question ("already downloaded — force?"), 429 a moment's wait, 400 a
/// bad NZB or link, 500 a disk that refused.
[[nodiscard]] QHttpServerResponse usenetAddReply(const UsenetWebAddResult& r)
{
    if (r.ok()) {
        return jsonSuccess(QJsonObject{{QStringLiteral("id"), r.itemId},
                                       {QStringLiteral("outcome"), int(r.outcome)}});
    }

    int code = 400;
    if (r.busy)
        code = 429;
    else if (r.outcome == UsenetWebAddOutcome::AlreadyDownloaded
             || r.outcome == UsenetWebAddOutcome::EpisodeDuplicate
             || r.outcome == UsenetWebAddOutcome::Duplicate)
        code = 409;
    else if (r.outcome == UsenetWebAddOutcome::Failed)
        code = 500;

    const QJsonObject root{
        {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code},
                                              {QStringLiteral("message"), r.error}}},
        {QStringLiteral("outcome"), int(r.outcome)},
    };
    return QHttpServerResponse(root, static_cast<QHttpServerResponse::StatusCode>(code));
}

[[nodiscard]] int usenetRowStatus(const QCborMap& row)
{
    return int(row.value(QStringLiteral("status")).toInteger());
}

/// What the Progress column shows: a post-processing stage moves no segments.
[[nodiscard]] double usenetShownPercent(const QCborMap& row)
{
    if (!row.value(QStringLiteral("missing")).toString().isEmpty())
        return 0.0;   // its disk unplugged
    return usenetStatusIsPostProcessing(usenetRowStatus(row))
               ? row.value(QStringLiteral("postPercent")).toDouble()
               : row.value(QStringLiteral("percent")).toDouble();
}

/// The Qt window's status words. The row's own statusText comes from the daemon,
/// which translates nothing.
[[nodiscard]] QString usenetStatusName(int status)
{
    switch (status) {
    case UsenetWireStatus::Queued:      return WebServer::tr("Queued");
    case UsenetWireStatus::Downloading: return WebServer::tr("Downloading");
    case UsenetWireStatus::Paused:      return WebServer::tr("Paused");
    case UsenetWireStatus::Complete:    return WebServer::tr("Complete");
    case UsenetWireStatus::Failed:      return WebServer::tr("Failed");
    case UsenetWireStatus::Verifying:   return WebServer::tr("Verifying");
    case UsenetWireStatus::Repairing:   return WebServer::tr("Repairing");
    case UsenetWireStatus::Unpacking:   return WebServer::tr("Unpacking");
    case UsenetWireStatus::Checking:    return WebServer::tr("Checking");
    default:                            return WebServer::tr("Unknown");
    }
}

/// Status plus the first reason worth reading — UsenetQueueModel's cascade.
[[nodiscard]] QString usenetStatusText(const QCborMap& row)
{
    if (const QString dir = row.value(QStringLiteral("missing")).toString(); !dir.isEmpty())
        return WebServer::tr("Files missing: %1 is not available").arg(dir);
    const QString text = usenetStatusName(usenetRowStatus(row));
    const QString sep = QStringLiteral(" — ");
    if (const QString e = row.value(QStringLiteral("error")).toString(); !e.isEmpty())
        return text + sep + e;
    const QString detail = row.value(QStringLiteral("postDetail")).toString();
    if (usenetStatusIsPostProcessing(usenetRowStatus(row)) && !detail.isEmpty())
        return text + sep + detail;
    if (const QString s = row.value(QStringLiteral("stalledReason")).toString(); !s.isEmpty())
        return text + sep + s;
    return text;
}

[[nodiscard]] QString usenetHealthText(const QCborMap& row)
{
    // A dash, not "100%": -1 means nothing was ever asked.
    const qint64 h = row.value(QStringLiteral("healthPercent")).toInteger(-1);
    return h < 0 ? QStringLiteral("—") : QStringLiteral("%1%").arg(qMin(h, qint64(100)));
}

[[nodiscard]] QString usenetHealthTitle(const QCborMap& row)
{
    const qint64 h = row.value(QStringLiteral("healthPercent")).toInteger(-1);
    if (h < 0)
        return WebServer::tr("Not checked.");
    QString note = row.value(QStringLiteral("healthProbed")).toBool()
        ? WebServer::tr("%1% of this release looks obtainable.").arg(h)
        : WebServer::tr("%1% by the NZB's own article counts. No server was asked.").arg(h);
    const qint64 missing = row.value(QStringLiteral("healthMissingBytes")).toInteger();
    const qint64 recovery = row.value(QStringLiteral("healthRecoveryBytes")).toInteger();
    if (missing > 0 && recovery >= missing)
        note += QLatin1Char('\n') + WebServer::tr("The PAR2 recovery volumes should cover the shortfall.");
    return note;
}

[[nodiscard]] QString usenetNameTitle(const QCborMap& row)
{
    const QString name = row.value(QStringLiteral("name")).toString();
    const bool has = row.value(QStringLiteral("hasPassword")).toBool();
    // The Qt model's own sentences, so they share its translations.
    if (row.value(QStringLiteral("passwordRequired")).toBool()) {
        return has ? WebServer::tr("%1\nThe password for this release did not work. "
                                   "Right-click to set a different one.").arg(name)
                   : WebServer::tr("%1\nThis release is password-protected. "
                                   "Right-click to set its password.").arg(name);
    }
    if (const qint64 m = row.value(QStringLiteral("missingSegments")).toInteger(); m > 0) {
        return WebServer::tr("%1\n%n article(s) could not be found on any server", nullptr, int(m))
                   .arg(name);
    }
    if (has)
        return WebServer::tr("%1\nA password is set for this release.").arg(name);
    return name;
}

/// The `t_*` sprite the Transfer page shows for the nearest state.
[[nodiscard]] QString usenetStatusIcon(int status)
{
    switch (status) {
    case UsenetWireStatus::Downloading: return QStringLiteral("t_downloading");
    case UsenetWireStatus::Paused:      return QStringLiteral("t_paused");
    case UsenetWireStatus::Complete:    return QStringLiteral("t_complete");
    case UsenetWireStatus::Failed:      return QStringLiteral("t_error");
    case UsenetWireStatus::Verifying:
    case UsenetWireStatus::Repairing:
    case UsenetWireStatus::Unpacking:   return QStringLiteral("t_completing");
    case UsenetWireStatus::Checking:    return QStringLiteral("t_connecting");
    default:                            return QStringLiteral("t_waiting");
    }
}

/// What the page script keys its menu and double-click on.
[[nodiscard]] QString usenetStatusKey(int status)
{
    switch (status) {
    case UsenetWireStatus::Queued:      return QStringLiteral("queued");
    case UsenetWireStatus::Downloading: return QStringLiteral("downloading");
    case UsenetWireStatus::Paused:      return QStringLiteral("paused");
    case UsenetWireStatus::Complete:    return QStringLiteral("complete");
    case UsenetWireStatus::Failed:      return QStringLiteral("failed");
    case UsenetWireStatus::Checking:    return QStringLiteral("checking");
    default:                            return QStringLiteral("post");
    }
}

/// Bold while working, red failed, grey paused, blue post-processing.
[[nodiscard]] QString usenetRowClass(int status)
{
    if (status == UsenetWireStatus::Failed)
        return QStringLiteral("un-failed");
    if (status == UsenetWireStatus::Paused)
        return QStringLiteral("un-paused");
    if (usenetStatusIsPostProcessing(status))
        return QStringLiteral("un-post");
    if (status == UsenetWireStatus::Downloading)
        return QStringLiteral("un-active");
    return {};
}

/// The release's payload: the biggest published file that is not a recovery
/// volume. From publishedFiles, never files[].finalPath — unpacking leaves that
/// empty on purpose, which is the Qt window's Open Folder defect.
[[nodiscard]] QCborMap usenetPayload(const QCborMap& row)
{
    QCborMap best;
    for (const auto& v : row.value(QStringLiteral("publishedFiles")).toArray()) {
        const QCborMap pf = v.toMap();
        if (pf.value(QStringLiteral("name")).toString().endsWith(QLatin1String(".par2"),
                                                                Qt::CaseInsensitive))
            continue;
        if (best.isEmpty()
            || pf.value(QStringLiteral("size")).toInteger()
                   > best.value(QStringLiteral("size")).toInteger())
            best = pf;
    }
    return best;
}

/// The published entry for one NZB file, matched by path.
[[nodiscard]] QCborMap usenetPublishedFor(const QCborMap& row, const QString& finalPath)
{
    if (finalPath.isEmpty())
        return {};
    for (const auto& v : row.value(QStringLiteral("publishedFiles")).toArray()) {
        const QCborMap pf = v.toMap();
        if (pf.value(QStringLiteral("path")).toString() == finalPath)
            return pf;
    }
    return {};
}

/// Whether Open plays rather than downloads — the incoming route's own split.
[[nodiscard]] QString usenetPlayFlag(const QString& name)
{
    const QString type = webFileTypeToken(name);
    return (type == QLatin1String("video") || type == QLatin1String("audio"))
               ? QStringLiteral("1") : QStringLiteral("0");
}

/// MFC colours the tab text (SetTabTextColor), and so does CategoryTabBar.
[[nodiscard]] QString categoryCssColor(quint32 color)
{
    if (color == kCategoryColorAuto)
        return {};
    return QStringLiteral("color:#%1").arg(color & 0xFFFFFFu, 6, 16, QLatin1Char('0'));
}

/// One value, or "first (and N other(s))" when a release's files disagree.
[[nodiscard]] QString collapseValues(const QStringList& values)
{
    QStringList distinct;
    for (const QString& v : values) {
        if (!v.isEmpty() && !distinct.contains(v))
            distinct << v;
    }
    if (distinct.size() <= 1)
        return distinct.value(0);
    return WebServer::tr("%1 (and %2 other(s))")
               .arg(distinct.first(), QString::number(distinct.size() - 1));
}

/// A JS string literal that is also safe inside a template and a <script>.
[[nodiscard]] QString jsString(const QString& s)
{
    QString json = QString::fromUtf8(
        QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact));
    json = json.mid(1, json.size() - 2);
    return json.replace(QLatin1Char('['), QStringLiteral("\\u005b"))
               .replace(QLatin1Char('<'), QStringLiteral("\\u003c"));
}

/// Raw values where the column is a number, like the Qt model's UserRole.
[[nodiscard]] bool usenetLess(const QCborMap& a, const QCborMap& b, const QString& column)
{
    const auto num = [](const QCborMap& m, QLatin1String key) {
        return m.value(key).toInteger();
    };
    if (column == QLatin1String("size"))
        return num(a, QLatin1String("totalBytes")) < num(b, QLatin1String("totalBytes"));
    if (column == QLatin1String("progress"))
        return usenetShownPercent(a) < usenetShownPercent(b);
    if (column == QLatin1String("status"))
        return usenetStatusRank(usenetRowStatus(a)) < usenetStatusRank(usenetRowStatus(b));
    if (column == QLatin1String("speed"))
        return num(a, QLatin1String("speed")) < num(b, QLatin1String("speed"));
    if (column == QLatin1String("remaining")) {
        // by ETA as the Qt list; unknown sorts as the longest
        const auto eta = [&num](const QCborMap& m) {
            const qint64 s = etaSeconds(num(m, QLatin1String("totalBytes")) - num(m, QLatin1String("progressBytes")),
                                        num(m, QLatin1String("speed")));
            return s >= 0 ? s : std::numeric_limits<qint64>::max();
        };
        return eta(a) < eta(b);
    }
    if (column == QLatin1String("priority"))
        return num(a, QLatin1String("priority")) < num(b, QLatin1String("priority"));
    if (column == QLatin1String("health")) {
        return a.value(QStringLiteral("healthPercent")).toInteger(-1)
             < b.value(QStringLiteral("healthPercent")).toInteger(-1);
    }
    if (column == QLatin1String("category"))
        return num(a, QLatin1String("category")) < num(b, QLatin1String("category"));
    return a.value(QStringLiteral("name")).toString().compare(
               b.value(QStringLiteral("name")).toString(), Qt::CaseInsensitive) < 0;
}

/// A Usenet row for the REST API: the wire row plus remaining / remainingTime.
[[nodiscard]] QJsonObject usenetRestJson(const QCborMap& row)
{
    QJsonObject o = row.toJsonObject();
    const int status = usenetRowStatus(row);
    const qint64 left = row.value(QStringLiteral("totalBytes")).toInteger()
                      - row.value(QStringLiteral("progressBytes")).toInteger();
    insertRemainingAt(o, status == UsenetWireStatus::Complete || usenetStatusIsPostProcessing(status),
                      std::max<qint64>(left, 0), row.value(QStringLiteral("speed")).toInteger());
    return o;
}

[[nodiscard]] QJsonObject rowJsonById(const QList<QCborMap>& rows, const QString& id)
{
    for (const QCborMap& row : rows) {
        if (row.value(QStringLiteral("id")).toString() == id)
            return row.toJsonObject();
    }
    return QJsonObject{{QStringLiteral("id"), id}};
}

[[nodiscard]] QString usenetUnavailableText()
{
    return WebServer::tr("Usenet engine unavailable");
}

[[nodiscard]] QString usenetNotFoundText()
{
    return WebServer::tr("Usenet item not found");
}

/// The Qt window's priority names.
[[nodiscard]] QString usenetPriorityName(int level)
{
    switch (level) {
    case 2:  return WebServer::tr("Very high");
    case 1:  return WebServer::tr("High");
    case -1: return WebServer::tr("Low");
    case -2: return WebServer::tr("Very low");
    default: return WebServer::tr("Normal");
    }
}

} // namespace

bool WebServer::usenetAvailable() const
{
    return m_usenetBackend && m_usenetBackend->available();
}

WebServer::WebSessionCheck WebServer::webSession(const QHttpServerRequest& request)
{
    WebSessionCheck s;
    m_noticeSession.clear();   // notices of this request: its session's (none without one)
    if (!m_sessionManager)
        return s;

    const QByteArray wanted = sessionCookieName();
    const QByteArray cookies = request.headers().combinedValue(QHttpHeaders::WellKnownHeader::Cookie);
    QString id;
    for (const QByteArray& part : cookies.split(';')) {
        const QByteArray pair = part.trimmed();
        if (pair.startsWith(wanted) && pair.size() > wanted.size() && pair.at(wanted.size()) == '=') {
            id = QString::fromLatin1(pair.mid(wanted.size() + 1));
            break;
        }
    }
    if (id.isEmpty() || !m_sessionManager->isValid(id))
        return s;
    m_noticeSession = id;
    s.id = id;
    s.valid = true;
    s.admin = m_sessionManager->isAdmin(id);
    return s;
}

QByteArray WebServer::sessionCookieName() const
{
    // Cookies ignore the port, so two instances on one host need two names.
    return QByteArrayLiteral("emuleqt_ses_") + QByteArray::number(m_tcpServer ? m_tcpServer->serverPort() : 0);
}

QByteArray WebServer::sessionCookie(const QString& sessionId, bool secure) const
{
    QByteArray cookie = sessionCookieName() + '=' + sessionId.toLatin1()
                      + QByteArrayLiteral("; Path=/; HttpOnly; SameSite=Strict");
    if (sessionId.isEmpty())
        cookie += QByteArrayLiteral("; Max-Age=0");
    if (secure)
        cookie += QByteArrayLiteral("; Secure");
    return cookie;
}

bool WebServer::sameOrigin(const QHttpServerRequest& request)
{
    // Browsers send Origin with cross-site POSTs; fall back to Referer when Origin
    // is absent. Neither header: not a browser form from elsewhere (curl, etc.).
    QByteArray source = request.headers().combinedValue(QHttpHeaders::WellKnownHeader::Origin);
    if (source.isEmpty())
        source = request.headers().combinedValue(QHttpHeaders::WellKnownHeader::Referer);
    if (source.isEmpty())
        return true;
    const QByteArray host = request.headers().combinedValue(QHttpHeaders::WellKnownHeader::Host);
    // a reverse proxy that puts its own Host in names the browser's here; a form on another
    // site cannot add the header
    const QByteArray proxied = request.headers().combinedValue(QByteArrayLiteral("X-Forwarded-Host"))
                                   .split(',').constFirst().trimmed();
    const QUrl url(QString::fromLatin1(source));
    if (!url.isValid() || url.host().isEmpty())
        return false;
    QString authority = url.host();
    if (authority.contains(QLatin1Char(':')))
        authority = QLatin1Char('[') + authority + QLatin1Char(']');
    if (url.port() != -1)
        authority += QLatin1Char(':') + QString::number(url.port());
    return authority.compare(QString::fromLatin1(host), Qt::CaseInsensitive) == 0
        || (!proxied.isEmpty() && authority.compare(QString::fromLatin1(proxied), Qt::CaseInsensitive) == 0);
}

void WebServer::addCorsHeaders(const QStringList& allowed, const QHttpServerRequest& request,
                               QHttpServerResponse& response)
{
    // the REST API and MCP (originAllowed() lets the same origins in there)
    const QString path = request.url().path();
    if (allowed.isEmpty() || (!path.startsWith(QLatin1StringView("/api/v1/")) && path != QLatin1StringView("/mcp")))
        return;
    const QByteArray origin = request.headers().combinedValue(QHttpHeaders::WellKnownHeader::Origin);
    if (origin.isEmpty())
        return;

    const auto normalized = [](QString o) {
        o = o.trimmed();
        while (o.endsWith(QLatin1Char('/')))
            o.chop(1);
        return o;
    };
    const QString wanted = normalized(QString::fromLatin1(origin));
    bool any = false;
    bool listed = false;
    for (const QString& entry : allowed) {
        const QString e = normalized(entry);
        any = any || e == QLatin1StringView("*");
        listed = listed || e.compare(wanted, Qt::CaseInsensitive) == 0;
    }
    if (!any && !listed)
        return;

    QHttpHeaders hdrs = response.headers();
    if (listed) {
        // Echo the origin: the reply differs per origin, so caches must key on it.
        hdrs.append(QHttpHeaders::WellKnownHeader::AccessControlAllowOrigin, origin);
        hdrs.append(QHttpHeaders::WellKnownHeader::Vary, QByteArrayLiteral("Origin"));
    } else {
        hdrs.append(QHttpHeaders::WellKnownHeader::AccessControlAllowOrigin, QByteArrayLiteral("*"));
    }
    if (request.method() == QHttpServerRequest::Method::Options) {
        hdrs.append(QHttpHeaders::WellKnownHeader::AccessControlAllowMethods,
                    QByteArrayLiteral("GET, POST, PUT, PATCH, DELETE, OPTIONS"));
        // Authorization: the Bearer form of the key; Mcp-*: the headers MCP checks against the body
        hdrs.append(QHttpHeaders::WellKnownHeader::AccessControlAllowHeaders,
                    QByteArrayLiteral("X-Api-Key, Authorization, Content-Type, MCP-Protocol-Version, Mcp-Method, "
                                      "Mcp-Name, Mcp-Session-Id, Last-Event-ID"));
        hdrs.append(QHttpHeaders::WellKnownHeader::AccessControlMaxAge, QByteArrayLiteral("600"));
    }
    response.setHeaders(std::move(hdrs));
}

QHttpServerResponse WebServer::redirectTo(const QString& location)
{
    // relative: a reverse proxy may serve this under a folder
    QHttpServerResponse resp(QHttpServerResponse::StatusCode::SeeOther);
    QHttpHeaders hdrs = resp.headers();
    hdrs.append(QHttpHeaders::WellKnownHeader::Location, location);
    resp.setHeaders(std::move(hdrs));
    return resp;
}

QList<QCborMap> WebServer::usenetRows(int category)
{
    QList<QCborMap> rows;
    if (!usenetAvailable())
        return rows;

    for (const auto& v : m_usenetBackend->queue()) {
        QCborMap row = v.toMap();
        // The daemon's per-item rate; decodedBytes moves in batches.
        if (usenetRowStatus(row) != UsenetWireStatus::Downloading || !row.contains(QStringLiteral("speed")))
            row.insert(QStringLiteral("speed"), qint64(0));

        if (category > 0 && row.value(QStringLiteral("category")).toInteger() != category)
            continue;
        rows.append(row);
    }
    return rows;
}

QJsonObject WebServer::usenetStatsJson(const QList<QCborMap>& rows) const
{
    int active = 0;
    qint64 total = 0;
    qint64 done = 0;
    qint64 progress = 0;
    QString stalled;
    for (const QCborMap& row : rows) {
        const int status = usenetRowStatus(row);
        // Post-processing counts as active: "0 active" during a repair reads as a stall.
        if (status == UsenetWireStatus::Downloading || status == UsenetWireStatus::Queued
            || usenetStatusIsPostProcessing(status)) {
            ++active;
        }
        total += row.value(QStringLiteral("totalBytes")).toInteger();
        done += row.value(QStringLiteral("decodedBytes")).toInteger();
        progress += row.value(QStringLiteral("progressBytes")).toInteger();
        // Queue-level, so every stalled row carries the same sentence.
        if (stalled.isEmpty())
            stalled = row.value(QStringLiteral("stalledReason")).toString();
    }

    QJsonObject out = m_usenetBackend ? m_usenetBackend->downloadSplit().toJsonObject()
                                      : QJsonObject{};
    out.insert(QStringLiteral("count"), int(rows.size()));
    out.insert(QStringLiteral("active"), active);
    out.insert(QStringLiteral("totalBytes"), total);
    out.insert(QStringLiteral("decodedBytes"), done);
    // Encoded like totalBytes, in-flight articles included; decodedBytes is neither.
    out.insert(QStringLiteral("progressBytes"), progress);
    out.insert(QStringLiteral("percent"), total > 0 ? int(std::min(progress, total) * 100 / total) : 0);
    out.insert(QStringLiteral("stalledReason"), stalled);
    return out;
}

WebServer::UsenetOpResult WebServer::applyUsenetItemOp(const QString& op, const QString& id,
                                                       const QString& value)
{
    if (!usenetAvailable())
        return {503, usenetUnavailableText()};
    if (!m_usenetBackend->contains(id))
        return {404, usenetNotFoundText()};

    if (op == QLatin1String("pause")) {
        if (!m_usenetBackend->pause(id))
            return {409, tr("Only a queued or downloading release can be paused")};
    } else if (op == QLatin1String("resume")) {
        if (!m_usenetBackend->resume(id))
            return {409, tr("Only a paused or failed release can be resumed")};
    } else if (op == QLatin1String("check")) {
        if (const QString why = m_usenetBackend->recheck(id); !why.isEmpty())
            return {409, why};
    } else if (op == QLatin1String("remove") || op == QLatin1String("removedelete")) {
        if (!m_usenetBackend->remove(id, op == QLatin1String("removedelete")))
            return {404, usenetNotFoundText()};
    } else if (op == QLatin1String("priority")) {
        bool ok = false;
        const int priority = value.toInt(&ok);
        if (!ok || priority < -2 || priority > 2)
            return {400, tr("priority must be a number from -2 to 2")};
        m_usenetBackend->setPriority(id, priority);
    } else if (op == QLatin1String("category")) {
        bool ok = false;
        const int category = value.toInt(&ok);
        if (!ok || !m_usenetBackend->categoryExists(category))
            return {400, tr("Unknown category")};
        m_usenetBackend->setCategory(id, category);
    } else if (op == QLatin1String("password")) {
        // Not trimmed: a passphrase is opaque, and empty is a deliberate clear.
        m_usenetBackend->setPassword(id, value);
    } else if (op == QLatin1String("skip") || op == QLatin1String("unskip")) {
        // File indices, comma-separated; the backend widens them to archive sets.
        QList<int> files;
        for (const QString& part : value.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            bool ok = false;
            const int index = part.trimmed().toInt(&ok);
            if (!ok || index < 0)
                return {400, tr("files must be a list of file numbers")};
            files.append(index);
        }
        if (files.isEmpty())
            return {400, tr("files must be a list of file numbers")};
        if (const QString why =
                m_usenetBackend->setFilesSkipped(id, files, op == QLatin1String("skip"));
            !why.isEmpty()) {
            return {409, why};
        }
    } else {
        return {400, tr("Unknown action")};
    }
    return {};
}

// --- REST ------------------------------------------------------------------

QHttpServerResponse WebServer::handleRestUsenetList(int category)
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());

    QJsonArray arr;
    for (const QCborMap& row : usenetRows(category))
        arr.append(usenetRestJson(row));
    return jsonSuccess(arr);
}

QHttpServerResponse WebServer::handleRestUsenetStats()
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());
    return jsonSuccess(usenetStatsJson(usenetRows()));
}

QHttpServerResponse WebServer::handleRestUsenetItem(const QString& id)
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());

    QCborMap details = m_usenetBackend->details(id);
    if (details.isEmpty())
        return jsonError(404, usenetNotFoundText());

    if (usenetRowStatus(details) != UsenetWireStatus::Downloading || !details.contains(QStringLiteral("speed")))
        details.insert(QStringLiteral("speed"), qint64(0));
    return jsonSuccess(usenetRestJson(details));
}

QHttpServerResponse WebServer::handleRestUsenetEntries(const QString& id,
                                                       const QString& fileIndexText)
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());

    bool ok = false;
    const int fileIndex = fileIndexText.toInt(&ok);
    if (!ok || fileIndex < 0)
        return jsonError(400, QStringLiteral("Invalid file index"));
    if (!m_usenetBackend->contains(id))
        return jsonError(404, usenetNotFoundText());
    return jsonSuccess(m_usenetBackend->archiveEntries(id, fileIndex).toJsonObject());
}

QHttpServerResponse WebServer::handleRestUsenetItemOp(const QString& id, const QString& op)
{
    if (op != QLatin1String("pause") && op != QLatin1String("resume")
        && op != QLatin1String("check"))
        return jsonError(404, QStringLiteral("Unknown Usenet action"));

    const UsenetOpResult r = applyUsenetItemOp(op, id, {});
    if (r.code != 200)
        return jsonError(r.code, r.message);
    return jsonSuccess(rowJsonById(usenetRows(), id));
}

QHttpServerResponse WebServer::handleRestUsenetPatch(const QString& id,
                                                     const QJsonObject& body)
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());
    if (!m_usenetBackend->contains(id))
        return jsonError(404, usenetNotFoundText());

    // Validate every field before changing any, so a bad one leaves the release
    // exactly as it was.
    QList<std::pair<QString, QString>> ops;
    if (body.contains(QStringLiteral("priority"))) {
        const QJsonValue v = body.value(QStringLiteral("priority"));
        const int p = v.toInt(99);
        if (!v.isDouble() || p < -2 || p > 2)
            return jsonError(400, tr("priority must be a number from -2 to 2"));
        ops.append({QStringLiteral("priority"), QString::number(p)});
    }
    if (body.contains(QStringLiteral("category"))) {
        const QJsonValue v = body.value(QStringLiteral("category"));
        if (!v.isDouble() || !m_usenetBackend->categoryExists(v.toInt(-1)))
            return jsonError(400, tr("Unknown category"));
        ops.append({QStringLiteral("category"), QString::number(v.toInt())});
    }
    if (body.contains(QStringLiteral("password"))) {
        const QJsonValue v = body.value(QStringLiteral("password"));
        if (!v.isString())
            return jsonError(400, QStringLiteral("password must be a string"));
        ops.append({QStringLiteral("password"), v.toString()});
    }
    for (const auto& [field, op] : {std::pair{QStringLiteral("skipFiles"), QStringLiteral("skip")},
                                    std::pair{QStringLiteral("unskipFiles"),
                                              QStringLiteral("unskip")}}) {
        if (!body.contains(field))
            continue;
        const QJsonValue v = body.value(field);
        const QJsonArray indices = v.toArray();
        bool valid = v.isArray() && !indices.isEmpty();
        QStringList parts;
        for (const QJsonValue& e : indices) {
            if (!e.isDouble() || e.toInt(-1) < 0 || e.toDouble() != double(e.toInt(-1))) {
                valid = false;
                break;
            }
            parts.append(QString::number(e.toInt()));
        }
        if (!valid)
            return jsonError(400, QStringLiteral("%1 must be a non-empty array of file indices")
                                      .arg(field));
        ops.append({op, parts.join(QLatin1Char(','))});
    }
    if (ops.isEmpty())
        return jsonError(400, QStringLiteral("Nothing to change: send priority, category, "
                                             "password, skipFiles or unskipFiles"));

    for (const auto& [op, value] : std::as_const(ops)) {
        if (const UsenetOpResult r = applyUsenetItemOp(op, id, value); r.code != 200)
            return jsonError(r.code, r.message);
    }
    return jsonSuccess(rowJsonById(usenetRows(), id));
}

QHttpServerResponse WebServer::handleRestUsenetDelete(const QString& id, bool deleteFiles)
{
    const UsenetOpResult r = applyUsenetItemOp(
        deleteFiles ? QStringLiteral("removedelete") : QStringLiteral("remove"), id, {});
    if (r.code != 200)
        return jsonError(r.code, r.message);
    return jsonSuccess(QJsonObject{{QStringLiteral("removed"), true},
                                   {QStringLiteral("deletedFiles"), deleteFiles}});
}

QHttpServerResponse WebServer::handleRestUsenetCategoryOp(const QString& categoryText,
                                                          const QString& op)
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());

    UsenetWebCategoryAction action = UsenetWebCategoryAction::Pause;
    if (op == QLatin1String("pause"))
        action = UsenetWebCategoryAction::Pause;
    else if (op == QLatin1String("resume"))
        action = UsenetWebCategoryAction::Resume;
    else if (op == QLatin1String("cancel"))
        action = UsenetWebCategoryAction::Cancel;
    else
        return jsonError(404, QStringLiteral("Unknown category action"));

    bool ok = false;
    const int category = categoryText.toInt(&ok);
    const int acted = ok ? m_usenetBackend->applyCategoryAction(category, action) : -1;
    if (acted < 0)
        return jsonError(400, tr("Unknown category"));
    return jsonSuccess(QJsonObject{{QStringLiteral("affected"), acted}});
}

QHttpServerResponse WebServer::handleUsenetEngineOp(bool paused)
{
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());
    m_usenetBackend->setEnginePaused(paused);
    return jsonSuccess(QJsonObject{{QStringLiteral("paused"), paused}});
}

QFuture<QHttpServerResponse> WebServer::handleUsenetAdd(const QHttpServerRequest& req,
                                                        bool restApi)
{
    if (!usenetAvailable())
        return finishedResponse(jsonError(503, usenetUnavailableText()));

    const QByteArray contentType =
        req.headers().combinedValue(QByteArrayLiteral("Content-Type")).toLower();
    const QByteArray body = req.body();

    // Options arrive three ways: a JSON body (REST, for a URL), a form body (the
    // page's URL adds, so a passphrase stays out of the URL), or the query string
    // beside a raw .nzb body.
    UsenetWebAddOptions options;
    QString url;
    QString name;
    QString categoryText;
    QString priorityText;

    if (restApi && contentType.startsWith("application/json")) {
        const QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject())
            return finishedResponse(jsonError(400, QStringLiteral("Invalid JSON body")));
        const QJsonObject o = doc.object();
        url = o.value(QStringLiteral("url")).toString();
        name = o.value(QStringLiteral("name")).toString();
        options.force = o.value(QStringLiteral("force")).toBool();
        options.password = o.value(QStringLiteral("password")).toString();
        options.paused = o.value(QStringLiteral("paused")).toBool();
        if (o.contains(QStringLiteral("category")))
            categoryText = QString::number(o.value(QStringLiteral("category")).toInt(-1));
        if (o.contains(QStringLiteral("priority")))
            priorityText = QString::number(o.value(QStringLiteral("priority")).toInt(99));
        if (url.isEmpty()) {
            return finishedResponse(jsonError(400, QStringLiteral(
                "A JSON body must carry \"url\"; post the .nzb itself as the body to add a file")));
        }
    } else {
        const bool form = contentType.startsWith("application/x-www-form-urlencoded");
        const QUrlQuery fields = form ? formBody(body) : QUrlQuery(req.query());
        const auto field = [&fields](const char* key) {
            return fields.queryItemValue(QLatin1String(key), QUrl::FullyDecoded);
        };
        url = field("url");
        name = field("name");
        options.force = queryFlag(field("force"));
        options.password = field("password");
        options.paused = queryFlag(field("paused"));
        categoryText = field("category");
        priorityText = field("priority");
        // the page's "New category..."
        if (!restApi && categoryText == u"-1") {
            QString notCreated;
            categoryText = QString::number(pickedCategory(
                QUrlQuery{{QStringLiteral("cat"), categoryText},
                          {QStringLiteral("newcat"), QString::fromLatin1(QUrl::toPercentEncoding(field("newcat")))}},
                notCreated));
            if (!notCreated.isEmpty())
                return finishedResponse(jsonError(409, tr("%1: %2").arg(notCreated, tr("category not created"))));
        }

        // Beside a raw body the passphrase rides a header, not the URL.
        const QByteArray pwHeader = req.headers().combinedValue(QByteArrayLiteral("X-Nzb-Password"));
        if (options.password.isEmpty() && !pwHeader.isEmpty())
            options.password = QUrl::fromPercentEncoding(pwHeader);

        if (url.isEmpty() && (form || body.isEmpty())) {
            return finishedResponse(
                jsonError(400, tr("Post the .nzb as the request body, or give a url")));
        }
    }

    return usenetAddResolved(url, name, options, categoryText, priorityText, body);
}

QFuture<QHttpServerResponse> WebServer::usenetAddResolved(const QString& url, const QString& name,
                                                          UsenetWebAddOptions options,
                                                          const QString& categoryText,
                                                          const QString& priorityText,
                                                          const QByteArray& body)
{
    if (!usenetAvailable())
        return finishedResponse(jsonError(503, usenetUnavailableText()));

    if (!categoryText.isEmpty()) {
        bool ok = false;
        options.category = categoryText.toInt(&ok);
        if (!ok || !m_usenetBackend->categoryExists(options.category))
            return finishedResponse(jsonError(400, tr("Unknown category")));
    }
    if (!priorityText.isEmpty()) {
        bool ok = false;
        options.priority = priorityText.toInt(&ok);
        if (!ok || options.priority < -2 || options.priority > 2) {
            return finishedResponse(
                jsonError(400, tr("priority must be a number from -2 to 2")));
        }
    }

    if (url.isEmpty())
        return finishedResponse(usenetAddReply(m_usenetBackend->addNzb(body, name, options)));

    // The fetch takes seconds and the reply goes when it lands. The callback owns
    // only the promise, so a web-server restart in the meantime is harmless.
    auto promise = std::make_shared<QPromise<QHttpServerResponse>>();
    promise->start();
    QFuture<QHttpServerResponse> future = promise->future();
    m_usenetBackend->addNzbUrl(url, options, [promise](const UsenetWebAddResult& r) {
        promise->addResult(usenetAddReply(r));
        promise->finish();
    });
    return future;
}

// --- Web UI (session) --------------------------------------------------------

QHttpServerResponse WebServer::handleWebUsenetAction(const QHttpServerRequest& req)
{
    const WebSessionCheck ses = webSession(req);
    const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
    if (!ses.valid)
        return jsonError(401, tr("Session expired — log in again"));
    if (!sameOrigin(req))
        return jsonError(403, QStringLiteral("Cross-site request refused"));
    if (!ses.admin)
        return jsonError(403, tr("Guests cannot change downloads"));
    if (!usenetAvailable())
        return jsonError(503, usenetUnavailableText());

    const QUrlQuery form = formBody(req.body());
    const QString op = form.queryItemValue(QStringLiteral("op"));
    const QString value = form.queryItemValue(QStringLiteral("v"), QUrl::FullyDecoded);

    if (op.startsWith(QLatin1String("cat"))) {
        // catpause / catresume / catcancel, with the category index in `v`.
        return handleRestUsenetCategoryOp(value, op.mid(3));
    }
    if (op == QLatin1String("enginepause") || op == QLatin1String("engineresume"))
        return handleUsenetEngineOp(op == QLatin1String("enginepause"));
    if (op == QLatin1String("clearcompleted"))
        return jsonSuccess(QJsonObject{{QStringLiteral("done"), m_usenetBackend->clearCompleted()}});

    const QStringList ids = form.allQueryItemValues(QStringLiteral("id"), QUrl::FullyDecoded);
    if (ids.isEmpty())
        return jsonError(400, tr("Nothing selected"));

    int done = 0;
    UsenetOpResult firstFailure;
    for (const QString& id : ids) {
        const UsenetOpResult r = applyUsenetItemOp(op, id, value);
        if (r.code == 200)
            ++done;
        else if (firstFailure.code == 200)
            firstFailure = r;
    }

    // A batch where some rows refused — pausing a finished release beside a
    // running one — still did what it could, the way the Qt toolbar does.
    if (done == 0)
        return jsonError(firstFailure.code, firstFailure.message);
    return jsonSuccess(QJsonObject{{QStringLiteral("done"), done},
                                   {QStringLiteral("message"), firstFailure.message}});
}

QHttpServerResponse WebServer::handleWebUsenetEntries(const QHttpServerRequest& req)
{
    const QUrlQuery query(req.query());
    const WebSessionCheck ses = webSession(req);
    const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
    if (!ses.valid)
        return jsonError(401, tr("Session expired — log in again"));
    return handleRestUsenetEntries(query.queryItemValue(QStringLiteral("id"), QUrl::FullyDecoded),
                                   query.queryItemValue(QStringLiteral("file")));
}

QFuture<QHttpServerResponse> WebServer::handleWebArchive(const QHttpServerRequest& req)
{
    const WebSessionCheck ses = webSession(req);
    const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
    if (!ses.valid)
        return finishedResponse(jsonError(401, tr("Session expired — log in again")));
    const QUrlQuery query(req.query());
    // a guest looks, and does not change what is downloaded first
    return listArchiveContents(query.queryItemValue(QStringLiteral("kind")),
                               query.queryItemValue(QStringLiteral("id"), QUrl::FullyDecoded),
                               query.queryItemValue(QStringLiteral("file")).toInt(), ses.admin)
        .then(this, [](const api::Result& r) {
            return QHttpServerResponse("application/json", QJsonDocument(r.body.toObject()).toJson(QJsonDocument::Compact),
                                       QHttpServerResponse::StatusCode(r.status));
        });
}

QFuture<api::Result> WebServer::listArchiveContents(const QString& kind, const QString& id, int fileIndex, bool fetch)
{
    if (!m_archiveLister)
        return api::Registry::finished(api::error(503, QStringLiteral("Archive listing unavailable")));
    auto promise = std::make_shared<QPromise<api::Result>>();
    promise->start();
    QFuture<api::Result> future = promise->future();
    m_archiveLister(kind, id, fileIndex, fetch, [promise](const ArchiveListed& listed) {
        using Status = ArchiveListing::Status;
        if (!listed) {
            promise->addResult(api::error(404, QStringLiteral("No such archive")));
            promise->finish();
            return;
        }
        const auto& [source, listing] = *listed;
        QString status;
        switch (listing.status) {
        case Status::Unknown:          status = QStringLiteral("unknown"); break;
        case Status::Scanned:          status = QStringLiteral("complete"); break;
        case Status::Incomplete:       status = QStringLiteral("incomplete"); break;
        case Status::HeadersEncrypted: status = QStringLiteral("encrypted"); break;
        case Status::InsufficientData: status = QStringLiteral("insufficientData"); break;
        case Status::NoContents:       status = QStringLiteral("noContents"); break;
        }
        // a page, not a dump: as many as one IPC reply carries
        QJsonArray items;
        for (const ArchiveListing::Row& r : listing.rows) {
            if (items.size() >= ArchiveListing::kMaxRows)
                break;
            QJsonObject row{{QStringLiteral("name"), r.name},
                            {QStringLiteral("directory"), r.directory},
                            {QStringLiteral("size"), qint64(r.size)},
                            {QStringLiteral("here"), r.complete}};
            if (!r.crc.isEmpty())
                row.insert(QStringLiteral("crc"), r.crc);
            if (!r.attributes.isEmpty())
                row.insert(QStringLiteral("attributes"), r.attributes);
            if (r.modified.isValid())
                row.insert(QStringLiteral("modified"), r.modified.toUTC().toString(Qt::ISODate));
            if (!r.comment.isEmpty())
                row.insert(QStringLiteral("comment"), r.comment);
            items.append(row);
        }
        promise->addResult(api::ok(QJsonObject{
            {QStringLiteral("name"), source.name},
            {QStringLiteral("fileIndex"), source.index},
            {QStringLiteral("size"), source.size},
            {QStringLiteral("downloaded"), source.complete},
            {QStringLiteral("skipped"), source.skipped},
            {QStringLiteral("status"), status},
            {QStringLiteral("waiting"), !source.skipped && listing.status != Status::Scanned
                                            && (source.waiting || listing.needsData)},
            {QStringLiteral("format"), listing.typeName},
            {QStringLiteral("marks"), QJsonArray::fromStringList(listing.marks)},
            {QStringLiteral("fileCount"), listing.fileCount},
            {QStringLiteral("items"), items}}));
        promise->finish();
    });
    return future;
}

// --- Page ------------------------------------------------------------------------

QString WebServer::mintPageStreamToken(const QString& sessionId)
{
    // Guests too: they may preview and browse Incoming.
    if (sessionId.isEmpty())
        return {};
    // A live poll would mint one every few seconds and push the playing one out of the store
    if (!m_reuseStreamToken.isEmpty()) {
        if (const auto scope = m_streamTokens.check(m_reuseStreamToken); scope && *scope == webTokenScope(sessionId))
            return m_reuseStreamToken;
    }
    return m_streamTokens.mint(webTokenScope(sessionId), kPageTokenIdle);
}

QString WebServer::buildUsenetPage(bool isAdmin, const QString& sessionId, const QUrlQuery& query)
{
    if (!usenetAvailable())
        return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("USENET_UNAVAILABLE")));

    const int currentCat = query.queryItemValue(QStringLiteral("cat")).toInt();
    const QList<DownloadCategory> cats =
        m_preferences ? m_preferences->categories() : QList<DownloadCategory>{};
    const int catCount = qMax(1, int(cats.size()));

    QString tabs;
    QStringList catNames;
    for (int i = 0; i < catCount; ++i) {
        const bool known = i < cats.size();
        // Index 0 is "All" on a tab, and "No category" as a thing to assign.
        const QString title = i == 0 ? tr("All") : cats.at(i).displayName();
        const QString assign = i == 0 ? tr("No category") : title;
        tabs += QStringLiteral("<a class=\"un-cattab%1\" href=\"?w=usenet&amp;cat=%2\" "
                               "data-cat=\"%2\" title=\"%3\" style=\"%4\">%5</a>")
                    .arg(argStr(i == currentCat ? QStringLiteral(" active") : QString()),
                         argStr(i),
                         argStr(known ? htmlText(cats.at(i).comment) : QString()),
                         argStr(known && i > 0 ? categoryCssColor(cats.at(i).color) : QString()),
                         argStr(htmlText(title)));
        catNames << jsString(assign);
    }

    QString prioOptions;
    QStringList levels;
    for (const int level : kUsenetPriorityLevels) {
        prioOptions += QStringLiteral("<option value=\"%1\"%2>%3</option>")
                           .arg(level)
                           .arg(level == 0 ? QStringLiteral(" selected") : QString(),
                                htmlText(usenetPriorityName(level)));
        levels << QStringLiteral("{p:%1,n:%2}").arg(level).arg(jsString(usenetPriorityName(level)));
    }

    // Whitelisted, because it lands inside a script literal.
    QString sort = query.queryItemValue(QStringLiteral("sort"));
    static const QRegularExpression word(QStringLiteral("^[a-z]{0,12}$"));
    if (!word.match(sort).hasMatch())
        sort.clear();

    QHash<QString, QString> vars;
    vars[QStringLiteral("StreamToken")] = mintPageStreamToken(sessionId);
    // Passed on to the incoming pages, which have no session of their own.
    vars[QStringLiteral("WebLang")] = WebTemplateEngine::jsEscape(webLanguage(sessionId));
    // The page script formats archive entry sizes itself, in formatByteSize's units.
    vars[QStringLiteral("UsenetUnitsJson")] = QStringLiteral("{\"list\":[%1]}").arg(QStringList{
        jsString(QCoreApplication::translate("Units", "Bytes")),
        jsString(QCoreApplication::translate("Units", "KB")),
        jsString(QCoreApplication::translate("Units", "MB")),
        jsString(QCoreApplication::translate("Units", "GB")),
        jsString(QCoreApplication::translate("Units", "TB")),
    }.join(QLatin1Char(',')));
    vars[QStringLiteral("IsAdmin")] = isAdmin ? QStringLiteral("1") : QStringLiteral("0");
    vars[QStringLiteral("UsenetCategoryTabs")] = tabs;
    vars[QStringLiteral("CategoryPicker")] = categoryPicker(isAdmin);
    vars[QStringLiteral("UsenetPriorityOptions")] = prioOptions;
    vars[QStringLiteral("UsenetCategoriesJson")] = QStringLiteral("{\"list\":") + QLatin1Char('[')
        + catNames.join(QLatin1Char(',')) + QStringLiteral("]}");
    vars[QStringLiteral("UsenetLevelsJson")] = QStringLiteral("{\"list\":") + QLatin1Char('[')
        + levels.join(QLatin1Char(',')) + QStringLiteral("]}");
    vars[QStringLiteral("UsenetCat")] = QString::number(currentCat);
    vars[QStringLiteral("UsenetSort")] = sort;
    vars[QStringLiteral("UsenetDesc")] =
        query.queryItemValue(QStringLiteral("desc")) == QLatin1String("1") ? QStringLiteral("1")
                                                                           : QStringLiteral("0");
    // AddNzbUrlDialog::kMaxUrls — the same cap on a pasted list.
    vars[QStringLiteral("UsenetMaxUrls")] = QStringLiteral("20");
    vars[QStringLiteral("UsenetList")] = buildUsenetList(sessionId, query);
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("USENET")), vars);
}

QString WebServer::buildUsenetList(const QString& /*sessionId*/, const QUrlQuery& query)
{
    if (!usenetAvailable())
        return QStringLiteral("<!--usenet-list--><div class=\"message\">%1</div>")
                   .arg(htmlText(usenetUnavailableText()));

    const int category = query.queryItemValue(QStringLiteral("cat")).toInt();
    const QString sort = query.queryItemValue(QStringLiteral("sort"));
    const bool desc = query.queryItemValue(QStringLiteral("desc")) == QLatin1String("1");

    // All of them for the summary, which the Qt window also counts over every tab.
    const QList<QCborMap> all = usenetRows();
    QList<QCborMap> rows;
    for (const QCborMap& row : all) {
        if (category <= 0 || row.value(QStringLiteral("category")).toInteger() == category)
            rows.append(row);
    }
    if (!sort.isEmpty()) {
        std::stable_sort(rows.begin(), rows.end(), [&sort, desc](const QCborMap& a, const QCborMap& b) {
            return desc ? usenetLess(b, a, sort) : usenetLess(a, b, sort);
        });
    }

    const QList<DownloadCategory> cats =
        m_preferences ? m_preferences->categories() : QList<DownloadCategory>{};
    const QString lineTmpl = m_templateEngine->section(QStringLiteral("USENET_LINE"));
    const QString fileTmpl = m_templateEngine->section(QStringLiteral("USENET_FILE_LINE"));

    QString lines;
    for (const QCborMap& row : std::as_const(rows)) {
        const QString id = row.value(QStringLiteral("id")).toString();
        const int status = usenetRowStatus(row);
        const qint64 total = row.value(QStringLiteral("totalBytes")).toInteger();
        const qint64 progress = row.value(QStringLiteral("progressBytes")).toInteger();
        const auto [previewFile, previewNote] = usenetPreviewTarget(row);
        const QCborMap payload = usenetPayload(row);
        const QCborArray files = row.value(QStringLiteral("files")).toArray();

        QString fileLines;
        for (const auto& fv : files) {
            const QCborMap f = fv.toMap();
            const QString fname = f.value(QStringLiteral("name")).toString();
            const QString finalPath = f.value(QStringLiteral("finalPath")).toString();
            const qint64 missing = f.value(QStringLiteral("missingSegments")).toInteger();
            const qint64 pct = f.value(QStringLiteral("percent")).toInteger();

            QHash<QString, QString> v;
            v[QStringLiteral("UsenetId")] = htmlText(id);
            v[QStringLiteral("UsenetFileIndex")] =
                QString::number(f.value(QStringLiteral("index")).toInteger(-1));
            v[QStringLiteral("UsenetFileName")] = htmlText(fname);
            v[QStringLiteral("UsenetFileType")] = webFileTypeToken(fname);
            v[QStringLiteral("UsenetFileSize")] = formatByteSize(f.value(QStringLiteral("size")).toInteger());
            v[QStringLiteral("UsenetFilePercent")] = QString::number(pct);
            v[QStringLiteral("UsenetFileStatus")] =
                missing > 0 ? htmlText(tr("%n article(s) missing", nullptr, int(missing)))
                            : (pct >= 100 ? htmlText(tr("Complete")) : QString());
            v[QStringLiteral("UsenetFileClass")] =
                f.value(QStringLiteral("isPar2")).toBool() ? QStringLiteral("un-par2") : QString();
            v[QStringLiteral("UsenetFileTitle")] = htmlText(finalPath);
            v[QStringLiteral("UsenetFilePreview")] =
                f.value(QStringLiteral("previewable")).toBool() ? QStringLiteral("1") : QStringLiteral("0");
            v[QStringLiteral("UsenetFileArchive")] =
                f.value(QStringLiteral("archive")).toBool() ? QStringLiteral("1") : QStringLiteral("0");
            v[QStringLiteral("UsenetFileNote")] = htmlText(f.value(QStringLiteral("previewNote")).toString());
            v[QStringLiteral("UsenetFileOpen")] =
                htmlText(usenetPublishedFor(row, finalPath).value(QStringLiteral("relPath")).toString());
            v[QStringLiteral("UsenetFileHasFinal")] =
                finalPath.isEmpty() ? QStringLiteral("0") : QStringLiteral("1");
            v[QStringLiteral("UsenetFilePlay")] = usenetPlayFlag(fname);
            fileLines += WebTemplateEngine::substitute(fileTmpl, v);
        }

        const int cat = int(row.value(QStringLiteral("category")).toInteger());
        const bool hasPw = row.value(QStringLiteral("hasPassword")).toBool();
        const qint64 speed = row.value(QStringLiteral("speed")).toInteger();

        QHash<QString, QString> v;
        v[QStringLiteral("UsenetId")] = htmlText(id);
        v[QStringLiteral("UsenetName")] = htmlText(row.value(QStringLiteral("name")).toString());
        v[QStringLiteral("UsenetNameTitle")] = htmlText(usenetNameTitle(row));
        v[QStringLiteral("UsenetLock")] =
            (hasPw || row.value(QStringLiteral("passwordRequired")).toBool())
                ? QStringLiteral("<span class=\"un-lock\">&#128274;</span>") : QString();
        const int shown = row.value(QStringLiteral("missing")).toString().isEmpty() ? status : int(UsenetWireStatus::Failed);
        v[QStringLiteral("UsenetStatusIcon")] = usenetStatusIcon(shown);
        v[QStringLiteral("UsenetStatusKey")] = usenetStatusKey(status);
        v[QStringLiteral("UsenetRowClass")] = usenetRowClass(shown);
        v[QStringLiteral("UsenetSize")] = formatByteSize(total);
        v[QStringLiteral("UsenetPercent")] =
            QString::number(std::clamp(usenetShownPercent(row), 0.0, 100.0), 'f', 1);
        v[QStringLiteral("UsenetStatus")] = htmlText(usenetStatusText(row));
        v[QStringLiteral("UsenetSpeed")] = speed > 0 ? formatByteRate(speed) : QString();
        v[QStringLiteral("UsenetRemaining")] =
            status == UsenetWireStatus::Complete || usenetStatusIsPostProcessing(status)
                ? QString()
                : formatRemaining(etaSeconds(total - progress, speed), total - progress);
        v[QStringLiteral("UsenetPriority")] =
            htmlText(usenetPriorityName(int(row.value(QStringLiteral("priority")).toInteger())));
        v[QStringLiteral("UsenetHealth")] = usenetHealthText(row);
        v[QStringLiteral("UsenetHealthTitle")] = htmlText(usenetHealthTitle(row));
        // Blank for index 0, the absence of a category; the bare number for one
        // the list no longer holds.
        v[QStringLiteral("UsenetCategory")] =
            cat <= 0 ? QString()
                     : (cat < cats.size() ? htmlText(cats.at(cat).displayName()) : QString::number(cat));
        v[QStringLiteral("UsenetPreviewFile")] = QString::number(previewFile);
        v[QStringLiteral("UsenetPreviewNote")] = htmlText(previewNote);
        v[QStringLiteral("UsenetOpen")] = htmlText(payload.value(QStringLiteral("relPath")).toString());
        v[QStringLiteral("UsenetHasPayload")] = payload.isEmpty() ? QStringLiteral("0") : QStringLiteral("1");
        v[QStringLiteral("UsenetOpenPlay")] = usenetPlayFlag(payload.value(QStringLiteral("name")).toString());
        v[QStringLiteral("UsenetHasPassword")] = hasPw ? QStringLiteral("1") : QStringLiteral("0");
        v[QStringLiteral("UsenetFileCount")] = QString::number(files.size());
        v[QStringLiteral("UsenetFiles")] = fileLines;
        lines += WebTemplateEngine::substitute(lineTmpl, v);
    }

    // The Qt window's summary line, plus the engine's rate: the web UI has no
    // status bar to show it in.
    const QJsonObject stats = usenetStatsJson(all);
    QString summary;
    QString summaryTitle;
    const int count = stats.value(QStringLiteral("count")).toInt();
    // UsenetPanel::updateSummary()'s sentences, so they share its translations.
    if (count == 0) {
        summary = tr("No Usenet downloads. Use \"Add NZB…\" to queue one.");
    } else {
        const int active = stats.value(QStringLiteral("active")).toInt();
        summary = tr("%1 download(s), %2 active — %3% complete")
                      .arg(QString::number(count), QString::number(active),
                           QString::number(stats.value(QStringLiteral("percent")).toInt()));
        if (const QString stalled = stats.value(QStringLiteral("stalledReason")).toString();
            !stalled.isEmpty())
            summary += tr(" — %1").arg(stalled);
        if (const qint64 rate = stats.value(QStringLiteral("rate")).toInteger(); rate > 0)
            summary += tr(" — %1").arg(formatByteRate(rate));

        const qint64 maxKb = stats.value(QStringLiteral("maxDownloadKb")).toInteger();
        const qint64 usenetKb = stats.value(QStringLiteral("usenetLimitKb")).toInteger();
        const qint64 ed2kKb = stats.value(QStringLiteral("ed2kBudgetKb")).toInteger();
        if (active > 0 && maxKb > 0) {
            if (usenetKb < maxKb)
                summary += tr(" — limited to %1 KB/s while eD2K downloads").arg(usenetKb);
            summaryTitle = tr("Download limit %1 KB/s: Usenet up to %2 KB/s, eD2K up to %3 KB/s.\n"
                              "Whichever network is idle lends its share to the other.")
                               .arg(QString::number(maxKb), QString::number(usenetKb),
                                    QString::number(ed2kKb));
        }
    }

    QHash<QString, QString> listVars;
    for (const char* col : {"name", "size", "progress", "status", "speed", "remaining",
                            "priority", "health", "category"}) {
        const QString c = QLatin1String(col);
        listVars[QStringLiteral("SortMark_") + c] =
            sort == c ? (desc ? QStringLiteral(" &#9660;") : QStringLiteral(" &#9650;")) : QString();
    }
    listVars[QStringLiteral("UsenetCount")] = QString::number(rows.size());
    listVars[QStringLiteral("UsenetSummary")] = htmlText(summary);
    listVars[QStringLiteral("UsenetSummaryTitle")] = htmlText(summaryTitle);
    listVars[QStringLiteral("UsenetEnginePaused")] =
        stats.value(QStringLiteral("paused")).toBool() ? QStringLiteral("1") : QStringLiteral("0");
    listVars[QStringLiteral("UsenetEmptyRow")] = rows.isEmpty()
        ? QStringLiteral("<tr><td class=\"left\" colspan=\"10\">%1</td></tr>")
              .arg(htmlText(tr("No Usenet downloads here.")))
        : QString();
    listVars[QStringLiteral("UsenetRows")] = lines;
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("USENET_LIST")),
                                         listVars);
}

QString WebServer::buildUsenetDetails(const QString& sessionId, const QString& id)
{
    if (!usenetAvailable())
        return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("USENET_DETAILS_GONE")));

    const QCborMap d = m_usenetBackend->details(id);
    if (d.isEmpty())
        return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("USENET_DETAILS_GONE")));

    const QCborMap payload = usenetPayload(d);
    const QString fileTmpl = m_templateEngine->section(QStringLiteral("USENET_DETAILS_FILE_LINE"));
    const QCborArray files = d.value(QStringLiteral("files")).toArray();

    QStringList posters;
    QStringList groups;
    qint64 newest = 0;
    qint64 doneSegs = 0;
    qint64 totalSegs = 0;
    QString fileLines;
    for (const auto& fv : files) {
        const QCborMap f = fv.toMap();
        posters << f.value(QStringLiteral("poster")).toString();
        for (const auto& g : f.value(QStringLiteral("groups")).toArray())
            groups << g.toString();
        newest = qMax(newest, f.value(QStringLiteral("date")).toInteger());
        const qint64 done = f.value(QStringLiteral("doneSegments")).toInteger();
        const qint64 segs = f.value(QStringLiteral("segmentCount")).toInteger();
        doneSegs += done;
        totalSegs += segs;

        const QString fname = f.value(QStringLiteral("name")).toString();
        const QString finalPath = f.value(QStringLiteral("finalPath")).toString();
        const qint64 missing = f.value(QStringLiteral("missingSegments")).toInteger();
        const qint64 pct = f.value(QStringLiteral("percent")).toInteger();

        QString title = f.value(QStringLiteral("subject")).toString();
        if (!finalPath.isEmpty())
            title += QLatin1Char('\n') + finalPath;
        if (const qint64 nzbMissing = f.value(QStringLiteral("nzbMissingSegments")).toInteger();
            nzbMissing > 0) {
            title += QLatin1Char('\n')
                     + tr("%n article(s) were never listed in the NZB", nullptr, int(nzbMissing));
        }

        QHash<QString, QString> v;
        v[QStringLiteral("UsenetId")] = htmlText(id);
        v[QStringLiteral("UsenetFileName")] = htmlText(fname);
        v[QStringLiteral("UsenetFileType")] = webFileTypeToken(fname);
        v[QStringLiteral("UsenetFileSize")] = formatByteSize(f.value(QStringLiteral("size")).toInteger());
        v[QStringLiteral("UsenetFilePercent")] = QString::number(pct);
        v[QStringLiteral("UsenetFileArticles")] = QStringLiteral("%1/%2").arg(done).arg(segs);
        v[QStringLiteral("UsenetFileMissing")] = missing > 0 ? QString::number(missing) : QString();
        v[QStringLiteral("UsenetFileStatus")] =
            htmlText(missing > 0  ? tr("%n article(s) missing", nullptr, int(missing))
                     : pct >= 100 ? tr("Complete")
                     : done > 0   ? tr("Downloading")
                                  : tr("Queued"));
        v[QStringLiteral("UsenetFileClass")] =
            f.value(QStringLiteral("isPar2")).toBool() ? QStringLiteral("un-par2") : QString();
        v[QStringLiteral("UsenetFileTitle")] = htmlText(title);
        v[QStringLiteral("UsenetFileOpen")] =
            htmlText(usenetPublishedFor(d, finalPath).value(QStringLiteral("relPath")).toString());
        v[QStringLiteral("UsenetFileHasFinal")] =
            finalPath.isEmpty() ? QStringLiteral("0") : QStringLiteral("1");
        v[QStringLiteral("UsenetFilePlay")] = usenetPlayFlag(fname);
        fileLines += WebTemplateEngine::substitute(fileTmpl, v);
    }

    QHash<QString, QString> vars;
    vars[QStringLiteral("UsenetId")] = htmlText(id);
    vars[QStringLiteral("UsenetName")] = htmlText(d.value(QStringLiteral("name")).toString());
    vars[QStringLiteral("UsenetSize")] = formatByteSize(d.value(QStringLiteral("totalBytes")).toInteger());
    vars[QStringLiteral("UsenetDate")] = newest > 0
        ? htmlText(webDateTime(QDateTime::fromSecsSinceEpoch(newest), sessionId))
        : QString();
    vars[QStringLiteral("UsenetStatus")] = htmlText(usenetStatusText(d));
    vars[QStringLiteral("UsenetHealth")] = usenetHealthText(d);
    vars[QStringLiteral("UsenetHealthTitle")] = htmlText(usenetHealthTitle(d));
    vars[QStringLiteral("UsenetPoster")] = htmlText(collapseValues(posters));
    vars[QStringLiteral("UsenetGroups")] = htmlText(collapseValues(groups));
    vars[QStringLiteral("UsenetArticles")] =
        htmlText(tr("%1 of %2").arg(QString::number(doneSegs), QString::number(totalSegs)));
    vars[QStringLiteral("UsenetFileCount")] = QString::number(files.size());
    vars[QStringLiteral("UsenetOpen")] = htmlText(payload.value(QStringLiteral("relPath")).toString());
    vars[QStringLiteral("UsenetHasPayload")] = payload.isEmpty() ? QStringLiteral("0") : QStringLiteral("1");
    vars[QStringLiteral("UsenetDetailsFiles")] = fileLines;
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("USENET_DETAILS")),
                                         vars);
}

// ---------------------------------------------------------------------------
// Languages
// ---------------------------------------------------------------------------

QHttpServerResponse WebServer::loginPage(const QString& failedHtml, const QString& next)
{
    const QString tmpl =
        m_templateEngine ? m_templateEngine->section(QStringLiteral("LOGIN")) : QString();
    if (tmpl.isEmpty()) {
        return QHttpServerResponse(QByteArrayLiteral("text/html"),
            QByteArrayLiteral("<html><body><h1>eMule Web Interface</h1><p>Template not loaded.</p></body></html>"));
    }

    QHash<QString, QString> vars;
    vars[QStringLiteral("CharSet")] = QStringLiteral("UTF-8");
    vars[QStringLiteral("eMuleAppName")] = QStringLiteral("eMule");
    vars[QStringLiteral("version")] = QString(kAppVersion);
    vars[QStringLiteral("WebControl")] = htmlText(tr("Web Control Panel"));
    vars[QStringLiteral("HtmlLang")] = htmlText(htmlLangCode(webLanguage({})));
    vars[QStringLiteral("FailedLogin")] = failedHtml;
    vars[QStringLiteral("LoginNext")] = htmlText(next);
    return QHttpServerResponse(QByteArrayLiteral("text/html"),
                               WebTemplateEngine::substitute(tmpl, vars).toUtf8());
}

QString WebServer::webLanguage(const QString& sessionId, const QString& requested) const
{
    if (!m_translations)
        return {};
    QString chosen = requested;
    if (m_sessionManager && !sessionId.isEmpty()) {
        if (const WebSession* s = m_sessionManager->session(sessionId); s && !s->language.isEmpty())
            chosen = s->language;
    }
    return m_translations->resolve(chosen, m_preferences ? m_preferences->language() : QString());
}

QString WebServer::languageOptions(const QString& sessionId) const
{
    const WebSession* session = m_sessionManager ? m_sessionManager->session(sessionId) : nullptr;
    const QString chosen = session ? session->language : QString();

    const auto option = [&chosen](const QString& code, const QString& label) {
        return QStringLiteral("<option value=\"%1\"%2>%3</option>")
            .arg(htmlText(code), code == chosen ? QStringLiteral(" selected") : QString(),
                 htmlText(label));
    };

    // "App language" names what that currently is, so choosing it is not a guess.
    const QString app = m_translations
        ? m_translations->resolve({}, m_preferences ? m_preferences->language() : QString())
        : QStringLiteral("en_US");
    QString html = option({}, tr("App language (%1)").arg(QLocale(app).nativeLanguageName()));
    html += option(QStringLiteral("en_US"), QStringLiteral("English"));
    if (m_translations) {
        for (const AppLanguage& lang : m_translations->availableLanguages())
            html += option(lang.code, lang.label);
    }
    return html;
}

QString WebServer::buildTorrentFiles(const QString& id, const QString& streamToken)
{
    const QCborMap row = id.isEmpty() ? QCborMap{} : m_torrentBackend->torrent(id);
    if (row.isEmpty())
        return {};

    QHash<QString, QString> vars;
    vars[QStringLiteral("TorrentName")] = htmlText(row.value(QStringLiteral("name")).toString());
    vars[QStringLiteral("TorrentIdUrl")] = htmlText(QString::fromLatin1(QUrl::toPercentEncoding(id)));
    vars[QStringLiteral("TorrentFileLines")] = torrentFileLines(id, streamToken, QStringLiteral("TORRENT_"));
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("TORRENT_FILES")),
                                         vars);
}

QString WebServer::torrentFileLines(const QString& id, const QString& streamToken, const QString& sections)
{
    // the files as a folder tree (as the GUI's lists), a folder's row before what is in it
    QList<QCborMap> files;
    QStringList paths;
    for (const auto& v : m_torrentBackend->details(id).value(QStringLiteral("files")).toArray()) {
        const QCborMap f = v.toMap();
        if (f.value(QStringLiteral("pad")).toBool())
            continue;   // alignment padding, not a real file
        files.append(f);
        paths.append(f.value(QStringLiteral("path")).toString());
    }
    const PathTree tree = PathTree::build(paths);
    const QString lineTmpl = m_templateEngine->section(
        sections + (sections.endsWith(QStringLiteral("TREE_")) ? QStringLiteral("LINE") : QStringLiteral("FILE_LINE")));
    const QString folderTmpl = m_templateEngine->section(sections + QStringLiteral("FOLDER_LINE"));

    struct Sum { qint64 size = 0; qint64 done = 0; int priority = -2; };   // -2 none yet, -1 they differ
    QList<Sum> sums(tree.nodes.size());
    for (qsizetype i = tree.nodes.size() - 1; i >= 0; --i) {   // a parent comes before its children
        const PathTree::Node& n = tree.nodes.at(i);
        if (n.item >= 0) {
            const QCborMap& f = files.at(n.item);
            sums[i] = {f.value(QStringLiteral("size")).toInteger(), f.value(QStringLiteral("done")).toInteger(),
                       int(f.value(QStringLiteral("priority")).toInteger(4))};
        }
        if (n.parent < 0)
            continue;
        Sum& up = sums[n.parent];
        up.size += sums.at(i).size;
        up.done += sums.at(i).done;
        up.priority = up.priority == -2 || up.priority == sums.at(i).priority ? sums.at(i).priority : -1;
    }
    // Same route the GUI's Preview opens; ':' kept so the id stays readable in the URL
    const QString previewBase = QStringLiteral("api/v1/torrents/")
        + QString::fromLatin1(QUrl::toPercentEncoding(id, QByteArrayLiteral(":"))) + QLatin1Char('/');
    const QString tokenQuery = QStringLiteral("/preview?token=")
        + QString::fromLatin1(QUrl::toPercentEncoding(streamToken));
    QString lines;
    constexpr int kIndentPx = 16;
    QList<int> todo(tree.roots.crbegin(), tree.roots.crend());
    while (!todo.isEmpty()) {
        const int node = todo.takeLast();
        const PathTree::Node& n = tree.nodes.at(node);
        QHash<QString, QString> v;
        v[QStringLiteral("TorrentId")] = htmlText(id);
        v[QStringLiteral("TorrentFileIndent")] = QString::number(n.depth * kIndentPx);
        v[QStringLiteral("TorrentFileFolder")] = n.parent < 0 ? QString() : htmlText(tree.nodes.at(n.parent).path);
        v[QStringLiteral("TorrentFileName")] = htmlText(n.name);
        if (n.item < 0) {
            const Sum& sum = sums.at(node);
            v[QStringLiteral("TorrentFileTitle")] = htmlText(n.path);
            v[QStringLiteral("TorrentFileSize")] = formatByteSize(sum.size);
            v[QStringLiteral("TorrentFilePercent")] = percentText(sum.done, sum.size);
            v[QStringLiteral("TorrentFilePriority")] = sum.priority < 0 ? QString() : htmlText(torrentFilePriorityText(sum.priority));
            v[QStringLiteral("TorrentFileClass")] = sum.priority == 0 ? QStringLiteral("tf-skip") : QString();
            lines += WebTemplateEngine::substitute(folderTmpl, v);
            todo.append(QList<int>(n.children.crbegin(), n.children.crend()));
            continue;
        }
        const QCborMap& f = files.at(n.item);
        const QString path = f.value(QStringLiteral("path")).toString();
        const qint64 size = f.value(QStringLiteral("size")).toInteger();
        const int priority = int(f.value(QStringLiteral("priority")).toInteger(4));
        const qint64 index = f.value(QStringLiteral("index")).toInteger(-1);
        v[QStringLiteral("TorrentFilePreviewUrl")] = index >= 0 && !streamToken.isEmpty()
            ? htmlText(previewBase + QString::number(index) + tokenQuery + playerArg(path)) : QString();
        v[QStringLiteral("TorrentFilePreviewOff")] = v.value(QStringLiteral("TorrentFilePreviewUrl")).isEmpty()
            ? QStringLiteral("hidden") : QString();
        const bool archive = getED2KFileTypeID(path) == ED2KFileType::Archive
            || getED2KFileTypeID(path) == ED2KFileType::CDImage;
        v[QStringLiteral("TorrentFileContentsOff")] = archive && index >= 0 && priority > 0 ? QString()
                                                                                           : QStringLiteral("hidden");
        v[QStringLiteral("TorrentFileIndex")] = QString::number(index);
        v[QStringLiteral("TorrentFileTitle")] = htmlText(path);
        v[QStringLiteral("TorrentFileType")] = webFileTypeToken(path);
        v[QStringLiteral("TorrentFileSize")] = formatByteSize(size);
        v[QStringLiteral("TorrentFilePercent")] =
            percentText(f.value(QStringLiteral("done")).toInteger(), size);
        v[QStringLiteral("TorrentFilePriority")] = htmlText(torrentFilePriorityText(priority));
        v[QStringLiteral("TorrentFileClass")] = priority <= 0 ? QStringLiteral("tf-skip") : QString();
        v[QStringLiteral("TorrentFileAvailability")] = htmlText(
            torrentAvailabilityText(f.value(QStringLiteral("availability")).toDouble(-1.0)));
        lines += WebTemplateEngine::substitute(lineTmpl, v);
    }
    return lines;
}

QString WebServer::webDateTime(const QDateTime& dt, const QString& sessionId, const QString& requested) const
{
    const DateFormatMode mode = dateFormatModeFromInt(m_preferences ? m_preferences->dateFormat() : 0);
    // webLanguage() is "" without translations: the OS locale then, as in the GUI
    const QLocale lang = mode == DateFormatMode::Language ? localeForLanguage(webLanguage(sessionId, requested))
                                                          : QLocale();
    return formatDateTime(dt, mode, lang);
}

} // namespace eMule
