#pragma once

/// @file ArticleFetcher.h
/// @brief One segment, end to end: BODY -> decode -> place in the file.
///
/// Also the same sequence with the payload left out: stat() asks STAT instead of
/// BODY and writes nothing, which is how the availability probe finds out
/// whether an account still holds an article without paying for it. Two verbs,
/// one sequence — the GROUP handling, the readiness check, the connect and the
/// typed outcome are identical, and a second class would have had to copy all
/// four.
///
/// The join between the three layers, and deliberately the only place that
/// knows about all of them. It holds no policy: which server to ask and what to
/// do about a failure belong to the pool and the queue respectively. What it
/// owns is the sequence — optional GROUP, then BODY, decode straight into the
/// writer at the offset the article states, and report a typed outcome.
///
/// Nothing buffers the article. The decoded bytes go from the socket's line
/// through the decoder into the file, and the only copy that exists is the
/// decoder's per-line scratch buffer.

#include "nntp/NntpError.h"
#include "nzb/NzbInfo.h"

#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>
#include <memory>

namespace eMule::usenet {

class ArticleWriter;
class BodyCommand;
class GroupCommand;
class NntpCommand;
class NntpSocket;
class StatCommand;

/// Encoded body bytes of one article in flight, written on the worker thread and
/// read on the queue's. What makes progress move between article completions.
using ArticleProgress = std::shared_ptr<std::atomic<qint64>>;

class ArticleFetcher : public QObject {
    Q_OBJECT

public:
    explicit ArticleFetcher(QObject* parent = nullptr);
    ~ArticleFetcher() override;

    /// Fetch @p segment over @p socket and write it through @p writer.
    ///
    /// @p socket must already be ready(); the fetcher never connects, because
    /// connection lifetime belongs to the pool. @p writer must be open, and
    /// must outlive the finished() signal.
    ///
    /// One of @p groups is selected first when non-empty. Almost no provider
    /// needs it for message-id access and it costs a round trip, so it is driven
    /// by NewsServer::joinGroup rather than done unconditionally. They are tried
    /// in order until the server knows one (NZBGet does the same): a cross-post
    /// is not missing because this server does not carry the first group.
    void fetch(NntpSocket* socket, const NzbSegment& segment,
               ArticleWriter* writer, const QStringList& groups = {});

    /// Ask whether @p segment exists on @p socket's server, transferring no
    /// payload. Reports through the same finished() signal, so a caller that
    /// only cares about the outcome needs no second code path.
    ///
    /// A `430` here is NntpError::ArticleNotFound exactly as it is for a body —
    /// which is what lets the queue's failover ladder decide "unavailable" the
    /// same way for both, meaning *every rung refused it* rather than *the first
    /// one did*.
    ///
    /// @p groups is honoured for the same reason fetch() honours it: a server
    /// that demands a selected group for BODY will demand one for STAT.
    void stat(NntpSocket* socket, const NzbSegment& segment, const QStringList& groups = {});

    /// Where fetch() publishes the body bytes read so far. Kept across runs.
    void setProgressSink(ArticleProgress sink) { m_progress = std::move(sink); }

    /// Largest file end an article may write to: a forged =ypart must not blow the file up.
    /// 0 = no limit. Kept across runs.
    void setMaxFileEnd(qint64 end) { m_maxFileEnd = end; }

    /// Whether the last stat() found the article. Meaningless after a fetch().
    [[nodiscard]] bool articleExists() const { return m_articleExists; }

    /// Filename the article declared in `=ybegin name=`. For an obfuscated post
    /// this is the only place the real name appears, so the queue reads it from
    /// the first segment of each file.
    [[nodiscard]] const QString& articleFileName() const { return m_articleFileName; }

    /// Total size of the whole file, from `=ybegin size=`.
    [[nodiscard]] qint64 declaredFileSize() const { return m_declaredFileSize; }

    /// The raw `=ybegin` line, see YencDecoder::rawBeginLine(). Empty when the
    /// body had none.
    [[nodiscard]] const QByteArray& rawBeginLine() const { return m_rawBeginLine; }

    /// `=ybegin part=`; 0 for a single-part post.
    [[nodiscard]] int yencPart() const { return m_yencPart; }

    /// The body decoded to its =yend but failed pcrc32/crc32 or the =yend size.
    /// Its bytes are in the file all the same (the decoder streams them), which
    /// is what the ed3k join needs to know: a range to verify and blame.
    [[nodiscard]] bool checksumFailed() const { return m_checksumFailed; }

    /// Decoded bytes this segment contributed.
    [[nodiscard]] qint64 decodedBytes() const { return m_decodedBytes; }

    /// Zero-based offset into the *final file* where those bytes landed, taken
    /// from the article's own `=ypart begin` (already `begin - 1`).
    ///
    /// It is the only authority on the question: an NZB's `<segment bytes>` is
    /// the encoded size, so no offset can be derived from the NZB at all. The
    /// queue needs it to know which byte ranges of a half-downloaded file are
    /// actually readable — see UsenetFileState::written.
    [[nodiscard]] qint64 decodedOffset() const { return m_decodedOffset; }

    /// Bytes before the end of a BODY at which the next one should be sent:
    /// everything the buffers can hold (Qt x2 for TLS, kernel, Linux doubling:
    /// 4 caps) plus two round trips of drain, so the provider never runs dry.
    /// Unlimited = the whole article, since it lands within one round trip.
    [[nodiscard]] static qint64 pipelineLookahead(qint64 bytesPerSecond, qint64 bufferCap,
                                                  qint64 latencyMs);

signals:
    /// The segment is done. @p error is NntpError::None on success.
    ///
    /// escalatesToNextLevel(error) distinguishes "this server does not have it"
    /// from "this connection went wrong" — the distinction the queue routes on.
    void finished(eMule::usenet::NntpError error, const QString& text);

    /// The BODY is close enough to its end that the next article should be
    /// pipelined behind it. At most once per fetch().
    void nearlyDone();

private:
    /// Which verb this run issues. The rest of the sequence is identical.
    enum class Mode { Body, Stat };

    void onCommandFinished(NntpCommand* command);
    bool beginRun(NntpSocket* socket, const NzbSegment& segment, const QStringList& groups);
    void startVerb();
    void startGroup();
    void startBody();
    void startStat();
    void onBodyProgress();
    void finish(NntpError error, const QString& text);
    void finishAsync(NntpError error, const QString& text);
    /// Frees this run's commands; the socket drops queued rejections of them.
    void releaseCommands();

    QPointer<NntpSocket> m_socket;
    ArticleWriter* m_writer = nullptr;
    NzbSegment m_segment;
    ArticleProgress m_progress;
    qint64 m_maxFileEnd = 0;
    QStringList m_groups;
    int m_groupIndex = 0;   ///< which of m_groups the GROUP in flight names
    Mode m_mode = Mode::Body;

    std::unique_ptr<GroupCommand> m_groupCommand;
    std::unique_ptr<BodyCommand> m_bodyCommand;
    std::unique_ptr<StatCommand> m_statCommand;

    QString m_articleFileName;
    QByteArray m_rawBeginLine;
    int m_yencPart = 0;
    bool m_checksumFailed = false;
    qint64 m_declaredFileSize = 0;
    qint64 m_decodedBytes = 0;
    qint64 m_decodedOffset = 0;

    /// Set when a write fails mid-article. The decode still runs to completion
    /// so the connection stays in sync, but the outcome is the write error.
    QString m_writeError;
    bool m_boundsExceeded = false;
    bool m_positioned = false;
    bool m_articleExists = false;
    bool m_nearlyDone = false;
    quint64 m_runId = 0;
};

} // namespace eMule::usenet
