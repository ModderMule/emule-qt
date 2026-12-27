#pragma once

/// @file JsonSerializers.h
/// @brief Header-only JSON serializers for core entity types.
///
/// Inline free functions converting eMule entity objects to QJsonObject
/// for use by the REST API web server.

#include "client/UpDownClient.h"
#include "files/AbstractFile.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "friends/Friend.h"
#include "search/SearchFile.h"
#include "server/Server.h"
#include "utils/OtherFunctions.h"
#include "utils/StringUtils.h"

#include <QJsonArray>
#include <QJsonObject>

namespace eMule {

// ---------------------------------------------------------------------------
// Status / priority to string helpers
// ---------------------------------------------------------------------------

[[nodiscard]] inline QString statusToString(PartFileStatus s)
{
    switch (s) {
    case PartFileStatus::Ready:        return QStringLiteral("ready");
    case PartFileStatus::Empty:        return QStringLiteral("empty");
    case PartFileStatus::WaitingForHash: return QStringLiteral("waitingforhash");
    case PartFileStatus::Hashing:      return QStringLiteral("hashing");
    case PartFileStatus::Error:        return QStringLiteral("error");
    case PartFileStatus::Insufficient: return QStringLiteral("insufficient");
    case PartFileStatus::Paused:       return QStringLiteral("paused");
    case PartFileStatus::Completing:   return QStringLiteral("completing");
    case PartFileStatus::Complete:     return QStringLiteral("complete");
    default:                           return QStringLiteral("unknown");
    }
}

[[nodiscard]] inline QString priorityToString(uint8 prio)
{
    switch (prio) {
    case 4:  return QStringLiteral("veryLow");
    case 0:  return QStringLiteral("low");
    case 1:  return QStringLiteral("normal");
    case 2:  return QStringLiteral("high");
    case 3:  return QStringLiteral("veryHigh");
    default: return QStringLiteral("auto");
    }
}

// ---------------------------------------------------------------------------
// Entity serializers
// ---------------------------------------------------------------------------

/// The Remaining column of every download list: "remaining" bytes left, "remainingTime"
/// seconds at the current speed; -1 = unknown (no speed or size). Both 0 when done.
inline void insertRemaining(QJsonObject& o, bool done, qint64 bytesLeft, qint64 seconds)
{
    o.insert(QStringLiteral("remaining"), done ? 0 : (bytesLeft >= 0 ? bytesLeft : -1));
    o.insert(QStringLiteral("remainingTime"), done ? 0 : (bytesLeft >= 0 ? seconds : -1));
}

/// insertRemaining() from bytes left and a speed in B/s.
inline void insertRemainingAt(QJsonObject& o, bool done, qint64 bytesLeft, qint64 speed)
{
    insertRemaining(o, done, bytesLeft, bytesLeft >= 0 ? etaSeconds(bytesLeft, speed) : -1);
}

/// Fake-file verdict: the three fields a download and a search result share.
inline void insertFakeVerdict(QJsonObject& o, const FakeFileVerdict& verdict, bool judged = true)
{
    o.insert(QStringLiteral("fakeScore"),   judged ? verdict.score : 0);
    o.insert(QStringLiteral("confidence"),  judged ? confidenceId(verdict.band) : QString());
    o.insert(QStringLiteral("fakeReasons"), judged ? QJsonArray::fromStringList(verdict.reasonIds())
                                                   : QJsonArray());
}

[[nodiscard]] inline QJsonObject toJson(const PartFile& f)
{
    QJsonObject o{
        {QStringLiteral("hash"),                 md4str(f.fileHash())},
        {QStringLiteral("fileName"),             f.fileName()},
        {QStringLiteral("fileSize"),             static_cast<qint64>(f.fileSize())},
        {QStringLiteral("completedSize"),        static_cast<qint64>(f.completedSize())},
        {QStringLiteral("percentCompleted"),     static_cast<double>(f.percentCompleted())},
        {QStringLiteral("status"),               statusToString(f.status())},
        {QStringLiteral("missing"),              f.missingFolder()},
        {QStringLiteral("datarate"),             static_cast<qint64>(f.shownDatarate())},
        {QStringLiteral("sourceCount"),          f.sourceCount()},
        {QStringLiteral("transferringSrcCount"), f.transferringSrcCount()},
        {QStringLiteral("a4afSourceCount"),      f.a4afSourceCount()},
        {QStringLiteral("downPriority"),        priorityToString(f.downPriority())},
        {QStringLiteral("isAutoDownPriority"),   f.isAutoDownPriority()},
        {QStringLiteral("isPaused"),             f.isPaused()},
        {QStringLiteral("isStopped"),            f.isStopped()},
        {QStringLiteral("category"),             static_cast<qint64>(f.category())},
        {QStringLiteral("previewFirst"),         f.previewPrio()},
        {QStringLiteral("pauseOnPreview"),       f.pauseOnPreview()},
        {QStringLiteral("path"),                 f.status() == PartFileStatus::Complete ? f.filePath() : QString()},
    };
    insertFakeVerdict(o, f.fakeVerdict());
    const PartFileStatus st = f.status();
    insertRemaining(o, st == PartFileStatus::Complete || st == PartFileStatus::Completing,
                    qint64(f.fileSize() - f.completedSize()), qint64(f.shownTimeRemaining()));
    return o;
}

[[nodiscard]] inline QJsonObject toJson(const Server& s)
{
    return QJsonObject{
        {QStringLiteral("name"),        s.name()},
        {QStringLiteral("address"),     s.address()},
        {QStringLiteral("ip"),          static_cast<qint64>(s.ipAddress().toNetworkUint32())},
        {QStringLiteral("addr"),        s.ipAddress().toString()},   // IPv6-capable form
        {QStringLiteral("addr6"),       s.hasBothFamilies() ? s.ipv6Address().toString() : QString()},
        {QStringLiteral("port"),        s.port()},
        {QStringLiteral("description"), s.description()},
        {QStringLiteral("version"),     s.version()},
        {QStringLiteral("users"),       static_cast<qint64>(s.users())},
        {QStringLiteral("files"),       static_cast<qint64>(s.files())},
        {QStringLiteral("ping"),        static_cast<qint64>(s.ping())},
        {QStringLiteral("failedCount"), static_cast<qint64>(s.failedCount())},
        {QStringLiteral("preference"),  static_cast<int>(s.preference())},
        {QStringLiteral("isStatic"),    s.isStaticMember()},
        {QStringLiteral("disabled"),    s.isDisabled()},
    };
}

[[nodiscard]] inline QJsonObject toJson(const Friend& f)
{
    return QJsonObject{
        {QStringLiteral("hash"),          f.hasUserhash() ? md4str(f.userHash().data()) : QString()},
        {QStringLiteral("name"),          f.name()},
        {QStringLiteral("ip"),            static_cast<qint64>(f.lastUsedAddress().toNetworkUint32())},
        {QStringLiteral("addr"),          f.lastUsedAddress().toString()},   // IPv6-capable form
        {QStringLiteral("port"),          f.lastUsedPort()},
        {QStringLiteral("lastSeen"),      static_cast<qint64>(f.lastSeen())},
        {QStringLiteral("hasFriendSlot"), f.friendSlot()},
        {QStringLiteral("hasKadID"),      f.hasKadID()},
    };
}

/// What peers and Kad told about a result: media tags, other names, comments. Only what is there.
inline void insertSearchExtras(QJsonObject& o, const SearchFile& f)
{
    constexpr qsizetype kMaxRows = 10;   // a page holds many results
    QJsonObject media;
    for (const auto& [key, tag] : {std::pair{"artist", FT_MEDIA_ARTIST}, {"album", FT_MEDIA_ALBUM},
                                   {"title", FT_MEDIA_TITLE}, {"codec", FT_MEDIA_CODEC}})
        if (const QString v = f.getStrTagValue(static_cast<uint8>(tag)); !v.isEmpty())
            media.insert(QLatin1StringView(key), v);
    for (const auto& [key, tag] : {std::pair{"length", FT_MEDIA_LENGTH}, {"bitrate", FT_MEDIA_BITRATE}})
        if (const auto v = f.getIntTagValue(static_cast<uint8>(tag)); v > 0)
            media.insert(QLatin1StringView(key), static_cast<qint64>(v));
    if (!media.isEmpty())
        o.insert(QStringLiteral("media"), media);

    QStringList names;
    for (const SearchFile* child : f.listChildren()) {
        if (names.size() >= kMaxRows)
            break;
        if (child->fileName() != f.fileName() && !names.contains(child->fileName()))
            names << child->fileName();
    }
    if (!names.isEmpty())
        o.insert(QStringLiteral("names"), QJsonArray::fromStringList(names));

    QJsonArray comments;
    for (const auto& [publisher, note] : f.kadNotesCache()) {
        if (comments.size() >= kMaxRows)
            break;
        if (!note.comment.isEmpty() || note.rating > 0)
            comments.append(QJsonObject{{QStringLiteral("rating"), note.rating},
                                        {QStringLiteral("comment"), note.comment}});
    }
    if (!comments.isEmpty())
        o.insert(QStringLiteral("comments"), comments);
    if (f.hasRating())
        o.insert(QStringLiteral("rating"), static_cast<qint64>(f.userRating()));
    if (f.isKadCommentSearchRunning())
        o.insert(QStringLiteral("notesSearchRunning"), true);
}

[[nodiscard]] inline QJsonObject toJson(const SearchFile& f)
{
    QJsonObject o{
        {QStringLiteral("hash"),                md4str(f.fileHash())},
        {QStringLiteral("fileName"),            f.fileName()},
        {QStringLiteral("fileSize"),            static_cast<qint64>(f.fileSize())},
        {QStringLiteral("fileType"),            f.fileType()},
        {QStringLiteral("sourceCount"),         static_cast<qint64>(f.sourceCount())},
        {QStringLiteral("completeSourceCount"), static_cast<qint64>(f.completeSourceCount())},
        {QStringLiteral("isKadResult"),         f.isKadResult()},
        {QStringLiteral("kadOrigin"),           f.isKadOrigin()},
        {QStringLiteral("webOrigin"),           f.isWebOrigin()},
        {QStringLiteral("spamRating"),          static_cast<qint64>(f.spamRating())},
        {QStringLiteral("seenBefore"),          f.seenBefore()},
        {QStringLiteral("seenNames"),           f.seenNames()},
        {QStringLiteral("firstSeen"),           f.firstSeen()},   // unix seconds, 0 = never
    };
    // a torrent / Usenet / web release an eNode server listed is not an eD2K
    // download; both empty for an eD2K file
    o.insert(QStringLiteral("metaKind"), !f.isMetaResult() ? QString()
                                         : f.meta().isNzb() ? QStringLiteral("nzb")
                                         : f.meta().isWeb() ? QStringLiteral("web")
                                         : f.meta().isContainer() ? QStringLiteral("container")
                                                                  : QStringLiteral("torrent"));
    o.insert(QStringLiteral("magnet"), f.meta().magnet);
    // torrent catalogue counts; 0 is never sent on the wire, so absent = unknown
    if (f.isMetaResult() && f.meta().isTorrent()) {
        if (f.meta().seeders != 0)
            o.insert(QStringLiteral("metaSeeders"), static_cast<qint64>(f.meta().seeders));
        if (f.meta().peers != 0)
            o.insert(QStringLiteral("metaPeers"), static_cast<qint64>(f.meta().peers));
    }
    // an ed3k file: its root names it, the hash is the root's first half; else empty
    if (f.isEd3kResult())
        o.insert(QStringLiteral("metaKind"), QStringLiteral("ed3k"));
    o.insert(QStringLiteral("ed3kRoot"), f.isEd3kResult() ? QString::fromLatin1(f.ed3kRoot().toHex()) : QString());
    insertFakeVerdict(o, f.fakeVerdict(), f.hasFakeVerdict());
    insertSearchExtras(o, f);
    return o;
}

/// A peer, as the upload, queue and source lists show it. Kept small on purpose:
/// the GUI's rows carry per-part bar data a REST or MCP client has no use for.
[[nodiscard]] inline QJsonObject toJson(const UpDownClient& c)
{
    QJsonObject o{
        {QStringLiteral("userName"),        c.userName()},
        {QStringLiteral("userHash"),        md4str(c.userHash())},
        {QStringLiteral("software"),        c.dbgGetFullClientSoftVer()},
        {QStringLiteral("addr"),            c.connectAddress().isNull() ? c.userAddress().toString()
                                                                        : c.connectAddress().toString()},
        {QStringLiteral("port"),            static_cast<qint64>(c.userPort())},
        {QStringLiteral("uploadState"),     c.uploadStateDisplayString()},
        {QStringLiteral("downloadState"),   c.downloadStateDisplayString()},
        {QStringLiteral("upDatarate"),      static_cast<qint64>(c.upDatarate())},
        {QStringLiteral("downDatarate"),    static_cast<qint64>(c.downDatarate())},
        {QStringLiteral("sessionUp"),       static_cast<qint64>(c.sessionUp())},
        {QStringLiteral("sessionDown"),     static_cast<qint64>(c.sessionDown())},
        {QStringLiteral("transferredUp"),   static_cast<qint64>(c.transferredUp())},
        {QStringLiteral("transferredDown"), static_cast<qint64>(c.transferredDown())},
        {QStringLiteral("queueScore"),      static_cast<qint64>(c.score(false) / 1000)},
        {QStringLiteral("queueRating"),     static_cast<qint64>(c.score(false, false, true) / 1000)},
        {QStringLiteral("waitTimeMs"),      static_cast<qint64>(c.getWaitTimeDelay())},
        {QStringLiteral("remoteQueueRank"), static_cast<qint64>(c.remoteQueueRank())},
        {QStringLiteral("isBanned"),        c.isBanned()},
        {QStringLiteral("isFriend"),        c.friendPtr() != nullptr},
        {QStringLiteral("hasLowID"),        c.hasLowID()},
    };
    if (const auto* uf = c.uploadFile())
        o.insert(QStringLiteral("uploadFileName"), uf->fileName());
    if (c.reqFile())
        o.insert(QStringLiteral("reqFileName"), c.reqFile()->fileName());
    return o;
}

} // namespace eMule
