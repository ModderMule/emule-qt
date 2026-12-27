#include "pch.h"
/// @file WebServerMedia.cpp
/// @brief GET /api/v1/media: length, codecs, languages and subtitles of a download or shared
///        file of any network, read from its headers as soon as they are here.

#include "webserver/WebServer.h"
#include "webserver/ApiOpBuilder.h"
#include "webserver/OpenApiWriter.h"
#include "webserver/UsenetWebBackend.h"

#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "media/MediaInfo.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/DiskPool.h"
#include "utils/FileTypeNames.h"
#include "utils/OtherFunctions.h"

#include <QCborArray>
#include <QCborMap>
#include <QFile>
#include <QJsonArray>
#include <QPromise>
#include <QTemporaryFile>

#include <algorithm>
#include <array>
#include <memory>

namespace eMule {

using namespace api;
using namespace api::build;

namespace {

using L = QLatin1StringView;

/// As the File Details dialog asks (MFC FileInfoDialog.cpp:801)
constexpr qint64 kHeadBytes = 16 * 1024;
/// Track lists sit near the start; what is fetched first, and copied out of an archive's volumes
constexpr qint64 kFetchBytes = 1024 * 1024;

/// The first bytes of a file that is spread over archive volumes, in a file of their own.
[[nodiscard]] bool copyHead(const QList<UsenetStreamPiece>& pieces, qint64 bytes, QFile& out)
{
    qint64 done = 0;
    for (const UsenetStreamPiece& piece : pieces) {
        if (done >= bytes)
            break;
        QFile in(piece.path);
        if (piece.virtualOffset != done || !in.open(QIODevice::ReadOnly) || !in.seek(piece.fileOffset))
            break;
        const qint64 want = std::min(bytes - done, piece.length > 0 ? piece.length : bytes);
        const QByteArray data = in.read(want);
        if (data.isEmpty() || out.write(data) != data.size())
            break;
        done += data.size();
        if (data.size() < want)
            break;
    }
    return done > 0 && out.flush();
}

/// @p src read on a worker thread.
[[nodiscard]] QJsonObject readMedia(const UsenetStreamSource& src, bool fetching)
{
    MediaInfo info;
    bool read = false;
    bool headOnly = false;
    if (src.complete || src.availableEnd >= std::min(kHeadBytes, std::max<qint64>(src.totalSize, 1))) {
        const bool plain = src.pieces.size() == 1 && src.pieces.first().fileOffset == 0;
        if (plain) {
            read = extractMediaInfo(src.pieces.first().path, info);
        } else if (QTemporaryFile head; head.open()) {
            const qint64 here = src.complete ? kFetchBytes : std::min(kFetchBytes, src.availableEnd);
            read = copyHead(src.pieces, here, head) && extractMediaInfo(head.fileName(), info);
            headOnly = true;
        }
    }
    const bool found = read && !info.tracks.empty();

    QJsonObject o{{s("name"), src.fileName},
                  {s("size"), src.totalSize},
                  {s("complete"), src.complete},
                  {s("status"), found ? s("ok") : src.complete ? s("noMedia") : s("insufficientData")},
                  {s("waiting"), !found && !src.complete && fetching}};
    if (!found)
        return o;

    // The containers without stream rates give the file's average: of the whole file, not of the part here
    if ((headOnly || info.fileSize != static_cast<uint64>(src.totalSize)) && src.totalSize > 0 && info.lengthSec >= 1.0
        && (info.fileFormat == u"Matroska" || info.fileFormat == u"WebM" || info.fileFormat == u"MPEG-4"
            || info.fileFormat == u"QuickTime")) {
        const auto rate = static_cast<uint32>(std::min(double(src.totalSize) * 8.0 / info.lengthSec, 4e9));
        const auto first = std::ranges::find(info.tracks, info.videoStreamCount > 0 ? MediaTrack::Kind::Video
                                                                                   : MediaTrack::Kind::Audio, &MediaTrack::kind);
        if (first != info.tracks.end())
            first->bitRate = rate;
        (info.videoStreamCount > 0 ? info.video.bitRate : info.audio.avgBytesPerSec) =
            info.videoStreamCount > 0 ? rate : rate / 8;
    }
    if (src.totalSize > 0)
        info.fileSize = static_cast<uint64>(src.totalSize);

    QCborMap fields;
    insertMediaInfoFields(fields, info);
    for (const auto& [from, to] : {std::pair{"mediaFormat", "format"}, {"mediaTitle", "title"}, {"mediaArtist", "artist"},
                                   {"mediaAlbum", "album"}, {"mediaLength", "length"},
                                   {"mediaLengthEstimated", "lengthEstimated"}, {"mediaBitrate", "bitrate"}}) {
        if (const QCborValue v = fields.value(L(from)); !v.isUndefined())
            o.insert(L(to), v.toJsonValue());
    }
    QJsonArray video, audio, subtitles;
    for (const MediaTrack& track : info.tracks) {
        QJsonObject row = track.toCbor().toJsonObject();
        row.remove(L("type"));
        (track.kind == MediaTrack::Kind::Video ? video
         : track.kind == MediaTrack::Kind::Audio ? audio : subtitles).append(row);
    }
    o.insert(s("video"), video);
    o.insert(s("audio"), audio);
    o.insert(s("subtitles"), subtitles);
    return o;
}

} // namespace

void WebServer::addMediaOperations()
{
    Operation op = make("media.info", Method::Get, "/api/v1/media/{kind}/{id}", "Media",
                        "Media info: length, codecs, audio languages, subtitles",
                        "Of a shared file or a download as far as it is here. status: ok, noMedia or "
                        "insufficientData (its start is missing; waiting: being fetched, ask again). "
                        "Languages are what the file states.");
    op.flags = ReadOnly;
    op.mcpTool = s("media_info");
    op.params = {
        pathStr(s("kind"), s("Network.")).oneOf({s("ed2k"), s("ed3k"), s("torrent"), s("usenet"), s("hoster")}),
        pathStr(s("id"), s("eD2K hash, ed3k root, else the item's id.")),
        queryInt(s("fileIndex"), s("Torrent, Usenet: file index; -1 = the largest.")).atLeast(-1).def(-1),
        queryBool(s("fetch"), s("Fetch its start first (eD2K, ed3k: with \"Enable seeking in downloads\" only).")).def(true),
    };
    const QJsonObject track = schemaObject({
        {s("codec"), schemaString()},
        {s("language"), schemaString(s("As stored: ISO 639 (spa) or BCP 47 (es-419). Left out: not stated."))},
        {s("languageName"), schemaString(s("In English."))},
        {s("name"), schemaString(s("The track's title."))},
        {s("default"), schemaBoolean()},
        {s("forced"), schemaBoolean()},
        {s("hearingImpaired"), schemaBoolean()},
        {s("commentary"), schemaBoolean()},
        {s("bitrate"), schemaInteger(s("kbit/s."))},
        {s("width"), schemaInteger()},
        {s("height"), schemaInteger()},
        {s("frameRate"), schemaNumber()},
        {s("aspectRatio"), schemaNumber()},
        {s("channels"), schemaInteger()},
        {s("sampleRate"), schemaInteger(s("Hz."))},
        {s("bitsPerSample"), schemaInteger()},
    });
    const QJsonObject tracks{{s("type"), s("array")}, {s("items"), track}};
    op.resultSchema = schemaObject({
        {s("name"), schemaString()},
        {s("size"), schemaInteger(s("Bytes."))},
        {s("complete"), schemaBoolean()},
        {s("status"), schemaString(s("ok, noMedia or insufficientData."))},
        {s("waiting"), schemaBoolean()},
        {s("format"), schemaString(s("Container."))},
        {s("title"), schemaString()},
        {s("artist"), schemaString()},
        {s("album"), schemaString()},
        {s("length"), schemaInteger(s("Seconds."))},
        {s("lengthEstimated"), schemaBoolean()},
        {s("bitrate"), schemaInteger(s("kbit/s, all streams."))},
        {s("video"), tracks},
        {s("audio"), tracks},
        {s("subtitles"), tracks},
    });
    op.asyncHandler = [this](const Call& c) {
        return mediaInfo(c.str(L("kind")), c.str(L("id")), static_cast<int>(c.integer(L("fileIndex"), -1)), c.flag(L("fetch")));
    };
    m_api.add(std::move(op));
}

QFuture<Result> WebServer::mediaInfo(const QString& kind, const QString& id, int index, bool fetch)
{
    const bool seeking = m_preferences && m_preferences->downloadSeeking();
    const auto fail = [](int code, const QString& text) { return Registry::finished(error(code, text)); };

    UsenetStreamSource src;
    bool fetching = fetch;
    if (kind == L("ed2k")) {
        std::array<uint8, 16> hash{};
        if (id.size() != 32 || decodeBase16(id, hash.data(), hash.size()) != hash.size())
            return fail(400, s("Invalid hash format"));
        PartFile* part = m_downloadQueue ? m_downloadQueue->fileByID(hash.data()) : nullptr;
        KnownFile* file = part ? part : m_sharedFiles ? m_sharedFiles->getFileByID(hash.data()) : nullptr;
        if (file) {
            src.found = true;
            src.fileName = file->fileName();
            src.totalSize = static_cast<qint64>(static_cast<uint64>(file->fileSize()));
            src.complete = !part || part->status() == PartFileStatus::Complete;
            src.pieces = {{src.complete ? file->filePath() : part->partDataPath(), 0, 0, src.totalSize}};
            if (!src.complete) {
                const qint64 head = std::min(kHeadBytes, src.totalSize);
                if (head > 0 && part->isCompleteBDSafe(0, static_cast<uint64>(head) - 1))
                    src.availableEnd = head;
                fetching = fetch && seeking && !part->isPaused() && !part->isStopped();
                if (fetching && src.totalSize > 0)
                    (void)part->fetchFirst({{0, static_cast<uint64>(std::min(kFetchBytes, src.totalSize)) - 1}});
            }
        }
    } else if (kind == L("ed3k")) {
        const QString root = id.toLower();
        fetching = fetch && seeking;
        if (m_ed3kStreamResolver)
            src = m_ed3kStreamResolver(root, 0, fetching);
        if (QString path, name; !src.found && m_ed3kFileResolver && m_ed3kFileResolver(root, path, name)) {
            src.found = true;   // a whole shared file
            src.fileName = name;
            src.complete = true;
            src.pieces = {{path, 0, 0, 0}};
        }
    } else if (kind == L("torrent")) {
        if (!m_btStreamResolver)
            return fail(503, s("BitTorrent engine not available"));
        src = m_btStreamResolver(id, index, 0, fetch);
    } else if (kind == L("usenet")) {
        if (!m_usenetStreamResolver)
            return fail(503, s("Usenet engine unavailable"));
        int file = index;
        if (index < 0 && m_usenetBackend) {
            const QCborMap item = m_usenetBackend->details(id);
            if (item.isEmpty())
                return fail(404, s("File not found"));
            // complete: what was unpacked, not the archives
            for (const QCborValue& v : item.value(L("publishedFiles")).toArray()) {
                const QCborMap f = v.toMap();
                const qint64 size = f.value(L("size")).toInteger();
                if (size <= src.totalSize || !isPlayableMedia(f.value(L("name")).toString()))
                    continue;
                src.found = true;
                src.complete = true;
                src.fileName = f.value(L("name")).toString();
                src.totalSize = size;
                src.pieces = {{f.value(L("path")).toString(), 0, 0, size}};
            }
            const auto [best, note] = usenetPreviewTarget(item);
            if (!src.found && best < 0)
                return fail(406, note.isEmpty() ? s("No video or audio file") : note);
            file = best;
        }
        UsenetStreamRequest ask;
        ask.itemId = id;
        ask.fileIndex = file;
        ask.wantLength = kFetchBytes;
        ask.fetch = fetch;
        if (!src.found)
            src = m_usenetStreamResolver(ask);
    } else {
        if (!m_hosterStreamResolver)
            return fail(503, s("Hoster downloads not available"));
        src = m_hosterStreamResolver(id, 0, fetch);
    }
    if (!src.found)
        return fail(404, s("File not found"));
    if (!src.notSeekableReason.isEmpty())
        return fail(406, src.notSeekableReason);

    auto promise = std::make_shared<QPromise<Result>>();
    promise->start();
    QFuture<Result> future = promise->future();
    // the file may be on a slow or sleeping drive
    diskPool().start([src, fetching, promise] {
        UsenetStreamSource file = src;
        if (file.totalSize <= 0 && file.pieces.size() == 1)
            file.totalSize = QFile(file.pieces.first().path).size();
        postToMainThread([promise, body = readMedia(file, fetching)] {
            promise->addResult(ok(body));
            promise->finish();
        });
    });
    return future;
}

} // namespace eMule
