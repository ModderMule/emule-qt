#include "nntp/ArticleFetcher.h"

#include "nntp/NntpCommand.h"
#include "nntp/NntpSocket.h"
#include "queue/ArticleWriter.h"

#include <QPointer>

#include <algorithm>
#include <limits>

namespace eMule::usenet {

namespace {

bool isValidGroupName(const QString& group)
{
    const auto trimmed = QStringView(group).trimmed();
    if (trimmed.isEmpty())
        return false;
    for (const QChar c : trimmed) {
        if (c == u'\r' || c == u'\n' || c == u'\0' || c.isSpace())
            return false;
    }
    return true;
}

} // namespace

ArticleFetcher::ArticleFetcher(QObject* parent)
    : QObject(parent)
{
}

ArticleFetcher::~ArticleFetcher()
{
    releaseCommands();
}

void ArticleFetcher::fetch(NntpSocket* socket, const NzbSegment& segment,
                           ArticleWriter* writer, const QStringList& groups)
{
    m_mode = Mode::Body;
    m_writer = writer;
    if (!beginRun(socket, segment, groups))
        return;

    // Checked after beginRun() cleared state but before anything is sent: a
    // closed writer is a local fault, and reporting it as a protocol error keeps
    // the queue from climbing the failover ladder over a full disk.
    if (!m_writer || !m_writer->isOpen()) {
        finish(NntpError::WriteFailed, QStringLiteral("Output file is not open"));
        return;
    }

    startVerb();
}

void ArticleFetcher::stat(NntpSocket* socket, const NzbSegment& segment,
                          const QStringList& groups)
{
    m_mode = Mode::Stat;
    m_writer = nullptr;   // deliberately: a probe must not be able to write
    if (!beginRun(socket, segment, groups))
        return;
    startVerb();
}

qint64 ArticleFetcher::pipelineLookahead(qint64 bytesPerSecond, qint64 bufferCap,
                                         qint64 latencyMs)
{
    if (bytesPerSecond <= 0)
        return std::numeric_limits<qint64>::max();
    return 4 * bufferCap + bytesPerSecond * 2 * std::max<qint64>(latencyMs, 0) / 1000;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool ArticleFetcher::beginRun(NntpSocket* socket, const NzbSegment& segment,
                              const QStringList& groups)
{
    ++m_runId;
    releaseCommands();   // on the socket that had them
    m_socket = socket;
    m_segment = segment;
    m_groups = groups;
    m_groupIndex = 0;
    m_articleFileName.clear();
    m_rawBeginLine.clear();
    m_yencPart = 0;
    m_checksumFailed = false;
    m_declaredFileSize = 0;
    m_decodedBytes = 0;
    m_decodedOffset = 0;
    m_writeError.clear();
    m_boundsExceeded = false;
    m_positioned = false;
    m_articleExists = false;
    m_nearlyDone = false;

    // Busy is fine: the command is pipelined behind the running one.
    if (!m_socket || !m_socket->acceptsCommands()) {
        finish(NntpError::Disconnected, QStringLiteral("Connection is not ready"));
        return false;
    }

    connect(m_socket, &NntpSocket::commandFinished,
            this, &ArticleFetcher::onCommandFinished, Qt::UniqueConnection);
    return true;
}

void ArticleFetcher::startVerb()
{
    // GROUP once per connection and group, not per article: the round trip also
    // kept a follower's BODY from being pipelined. BODY by message-id does not
    // depend on the group, so a GROUP still in flight ahead of us is harmless.
    // Any of the file's groups will do, so one already selected is kept.
    if (!m_groups.isEmpty()
        && (m_socket->selectedGroup().isEmpty() || !m_groups.contains(m_socket->selectedGroup()))) {
        startGroup();
        return;
    }
    if (m_mode == Mode::Stat)
        startStat();
    else
        startBody();
}

void ArticleFetcher::startGroup()
{
    while (m_groupIndex < m_groups.size() && !isValidGroupName(m_groups.at(m_groupIndex)))
        ++m_groupIndex;
    if (m_groupIndex >= m_groups.size()) {
        finishAsync(NntpError::GroupNotFound, QStringLiteral("No valid newsgroup in article"));
        return;
    }
    const QString& group = m_groups.at(m_groupIndex);
    m_groupCommand = std::make_unique<GroupCommand>(group);
    m_socket->setSelectedGroup(group);   // optimistic; undone on failure
    m_socket->sendCommand(m_groupCommand.get());
}

void ArticleFetcher::startStat()
{
    if (bracketMessageId(m_segment.messageId).isEmpty()) {
        finishAsync(NntpError::ArticleNotFound,
                    QStringLiteral("Invalid message-id: %1").arg(m_segment.messageId.toString()));
        return;
    }
    m_statCommand = std::make_unique<StatCommand>(m_segment.messageId);
    m_socket->sendCommand(m_statCommand.get());
}

void ArticleFetcher::startBody()
{
    if (bracketMessageId(m_segment.messageId).isEmpty()) {
        finishAsync(NntpError::ArticleNotFound,
                    QStringLiteral("Invalid message-id: %1").arg(m_segment.messageId.toString()));
        return;
    }

    const qint64 maxFileEnd = m_maxFileEnd;

    // The sink runs inside the socket's readyRead, once per decoded line. It
    // seeks lazily: the offset only becomes known when =ypart arrives, which is
    // after =ybegin and before any payload.
    m_bodyCommand = std::make_unique<BodyCommand>(
        m_segment.messageId, [this, maxFileEnd](QByteArrayView chunk) {
            if (!m_writeError.isEmpty() || m_boundsExceeded)
                return;

            const YencDecoder& dec = m_bodyCommand->decoder();
            // a range it can't have: nothing written, fails as a size mismatch at =yend
            if (!dec.partValid() || dec.limitExceeded()
                || (dec.requiresPartHeader() && !dec.hasPartHeader())) {
                return;
            }

            const qint64 offset = dec.offset();
            if (maxFileEnd > 0
                && (offset > maxFileEnd || m_decodedBytes > maxFileEnd - offset
                    || chunk.size() > maxFileEnd - offset - m_decodedBytes)) {
                m_boundsExceeded = true;
                return;
            }
            if (dec.hasPartHeader() && dec.partEnd() > 0
                && (m_decodedBytes > dec.partEnd() - offset
                    || chunk.size() > dec.partEnd() - offset - m_decodedBytes)) {
                m_boundsExceeded = true;
                return;
            }

            if (!m_positioned) {
                // YencDecoder::offset() has already applied the 1-based
                // correction; a single-part post with no =ypart reports 0.
                m_decodedOffset = offset;
                if (!m_writer->seekTo(m_decodedOffset, m_writeError))
                    return;
                m_positioned = true;
            }
            if (!m_writer->write(chunk, m_writeError))
                return;
            m_decodedBytes += chunk.size();
        });
    m_bodyCommand->setMaxEnd(maxFileEnd);

    connect(m_socket, &NntpSocket::bodyProgress,
            this, &ArticleFetcher::onBodyProgress, Qt::UniqueConnection);

    const QPointer<ArticleFetcher> self(this);
    const quint64 runId = m_runId;
    m_socket->sendCommand(m_bodyCommand.get());
    if (!self || m_runId != runId || !m_bodyCommand || m_bodyCommand->failed())
        return;

    onBodyProgress();
}

void ArticleFetcher::onBodyProgress()
{
    if (!m_socket || !m_bodyCommand || m_bodyCommand->failed())
        return;
    // Still queued behind another command: nothing of ours drained yet.
    const qint64 drained = m_socket->currentCommand() == m_bodyCommand.get()
                               ? m_socket->commandBodyBytes()
                               : 0;
    if (m_progress) {
        m_progress->store(m_segment.bytes > 0 ? std::min(drained, m_segment.bytes) : drained,
                          std::memory_order_relaxed);
    }
    if (m_nearlyDone)
        return;
    const qint64 lookahead = pipelineLookahead(m_socket->readRateLimit(),
                                               m_socket->readBufferCapBytes(),
                                               m_socket->responseLatencyMs());
    if (m_segment.bytes > 0 && m_segment.bytes - drained > lookahead)
        return;
    m_nearlyDone = true;
    emit nearlyDone();
}

void ArticleFetcher::onCommandFinished(NntpCommand* command)
{
    if (command == m_groupCommand.get()) {
        if (m_groupCommand->failed()) {
            if (m_socket && m_socket->selectedGroup() == m_groups.value(m_groupIndex))
                m_socket->setSelectedGroup({});
            const NntpError error = m_groupCommand->error();
            // This server does not carry that group; a cross-post has others.
            if (error == NntpError::GroupNotFound && m_socket
                && m_groupIndex + 1 < m_groups.size()) {
                ++m_groupIndex;
                // Still inside the old command's commandFinished: keep it alive.
                const auto previous = std::move(m_groupCommand);
                startGroup();
                return;
            }
            finish(error, m_groupCommand->errorText());
            return;
        }
        if (m_mode == Mode::Stat)
            startStat();
        else
            startBody();
        return;
    }

    if (command == m_statCommand.get()) {
        m_articleExists = m_statCommand->exists();
        if (m_statCommand->failed()) {
            finish(m_statCommand->error(), m_statCommand->errorText());
            return;
        }
        finish(NntpError::None, QString{});
        return;
    }

    if (command != m_bodyCommand.get())
        return;

    const YencDecoder& decoder = m_bodyCommand->decoder();
    m_articleFileName = decoder.fileName();
    m_declaredFileSize = decoder.fileSize();
    m_rawBeginLine = decoder.rawBeginLine();
    m_yencPart = decoder.partNumber();
    m_checksumFailed = decoder.status() == YencDecoder::Status::CrcMismatch
                       || decoder.status() == YencDecoder::Status::SizeMismatch;

    // A write failure outranks a damaged article: a full disk is not something a
    // different server can fix, and reporting it as "article not found" would
    // send the queue climbing the failover ladder for nothing.
    if (!m_writeError.isEmpty()) {
        finish(NntpError::WriteFailed, m_writeError);
        return;
    }
    if (m_bodyCommand->failed()) {
        finish(m_bodyCommand->error(), m_bodyCommand->errorText());
        return;
    }
    if (m_boundsExceeded) {
        m_checksumFailed = true;
        finish(NntpError::ArticleCorrupt, QStringLiteral("Decoded article exceeded size bounds"));
        return;
    }
    finish(NntpError::None, QString{});
}

void ArticleFetcher::finish(NntpError error, const QString& text)
{
    if (m_socket) {
        disconnect(m_socket, &NntpSocket::commandFinished,
                   this, &ArticleFetcher::onCommandFinished);
        disconnect(m_socket, &NntpSocket::bodyProgress,
                   this, &ArticleFetcher::onBodyProgress);
    }
    emit finished(error, text);
}

void ArticleFetcher::finishAsync(NntpError error, const QString& text)
{
    if (m_socket) {
        disconnect(m_socket, &NntpSocket::commandFinished,
                   this, &ArticleFetcher::onCommandFinished);
        disconnect(m_socket, &NntpSocket::bodyProgress,
                   this, &ArticleFetcher::onBodyProgress);
        for (const NntpCommand* c : {static_cast<const NntpCommand*>(m_groupCommand.get()),
                                     static_cast<const NntpCommand*>(m_statCommand.get()),
                                     static_cast<const NntpCommand*>(m_bodyCommand.get())})
            m_socket->forgetCommand(c);
        m_socket = nullptr;
    }
    const quint64 runId = m_runId;
    QMetaObject::invokeMethod(
        this,
        [this, runId, error, text] {
            if (runId != m_runId)
                return;
            finish(error, text);
        },
        Qt::QueuedConnection);
}

void ArticleFetcher::releaseCommands()
{
    if (m_socket) {
        m_socket->forgetCommand(m_groupCommand.get());
        m_socket->forgetCommand(m_statCommand.get());
        m_socket->forgetCommand(m_bodyCommand.get());
    }
    m_groupCommand.reset();
    m_bodyCommand.reset();
    m_statCommand.reset();
}

} // namespace eMule::usenet
