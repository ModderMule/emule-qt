/// @file tst_IpcProtocol.cpp
/// @brief Unit tests for IPC wire protocol framing.

#include "IpcProtocol.h"
#include "TestHelpers.h"

#include <QCborValue>
#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QtEndian>
#include <QTest>

using namespace eMule::Ipc;

class tst_IpcProtocol : public QObject {
    Q_OBJECT

private slots:
    void pushGroupOf_masksOnlyRowUpdates();
    void encodeFrame_producesCorrectHeader();
    void encodeFrame_cborArrayOverload();
    void tryDecodeFrame_roundTrip();
    void tryDecodeFrame_insufficientData();
    void tryDecodeFrame_incompletePayload();
    void tryDecodeFrame_oversizedPayload();
    void tryDecodeFrame_nonArrayPayload();
    void tryDecodeFrame_multipleFrames();
    void msgTypeEnum_values();
    void msgTypeEnum_isUnique();
};

void tst_IpcProtocol::encodeFrame_producesCorrectHeader()
{
    const QByteArray payload("hello");
    const QByteArray frame = encodeFrame(payload);

    // Frame = 4-byte header + payload
    QCOMPARE(frame.size(), FrameHeaderSize + payload.size());

    // Header is big-endian uint32 of payload length
    const auto len = qFromBigEndian<uint32_t>(
        reinterpret_cast<const uint8_t*>(frame.constData()));
    QCOMPARE(len, static_cast<uint32_t>(payload.size()));

    // Payload follows header
    QCOMPARE(frame.mid(FrameHeaderSize), payload);
}

void tst_IpcProtocol::encodeFrame_cborArrayOverload()
{
    QCborArray arr;
    arr.append(100);
    arr.append(1);
    arr.append(QStringLiteral("test"));

    const QByteArray frame = encodeFrame(arr);
    QVERIFY(frame.size() > FrameHeaderSize);

    // Should be decodable
    auto result = tryDecodeFrame(frame);
    QVERIFY(result.has_value());
    QCOMPARE(result->message.size(), 3);
    QCOMPARE(result->message.at(0).toInteger(), 100);
}

void tst_IpcProtocol::tryDecodeFrame_roundTrip()
{
    QCborArray original;
    original.append(110);
    original.append(42);

    const QByteArray frame = encodeFrame(original);
    auto result = tryDecodeFrame(frame);

    QVERIFY(result.has_value());
    QCOMPARE(result->bytesConsumed, frame.size());
    QCOMPARE(result->message.size(), original.size());
    QCOMPARE(result->message.at(0).toInteger(), 110);
    QCOMPARE(result->message.at(1).toInteger(), 42);
}

void tst_IpcProtocol::tryDecodeFrame_insufficientData()
{
    // Less than 4 bytes
    QByteArray buf(3, '\0');
    QVERIFY(!tryDecodeFrame(buf).has_value());

    // Empty buffer
    QVERIFY(!tryDecodeFrame(QByteArray()).has_value());
}

void tst_IpcProtocol::tryDecodeFrame_incompletePayload()
{
    QCborArray arr;
    arr.append(100);
    arr.append(0);

    QByteArray frame = encodeFrame(arr);
    // Truncate the payload
    frame.chop(2);

    QVERIFY(!tryDecodeFrame(frame).has_value());
}

void tst_IpcProtocol::tryDecodeFrame_oversizedPayload()
{
    // Craft a header claiming > MaxPayloadSize
    uint8_t header[4];
    qToBigEndian<uint32_t>(MaxPayloadSize + 1, header);
    QByteArray buf(reinterpret_cast<const char*>(header), 4);

    QVERIFY(!tryDecodeFrame(buf).has_value());
}

void tst_IpcProtocol::tryDecodeFrame_nonArrayPayload()
{
    // Encode a CBOR map instead of array
    QCborMap map;
    map.insert(QStringLiteral("key"), QStringLiteral("value"));
    QByteArray cborData = QCborValue(map).toCbor();
    QByteArray frame = encodeFrame(cborData);

    QVERIFY(!tryDecodeFrame(frame).has_value());
}

void tst_IpcProtocol::tryDecodeFrame_multipleFrames()
{
    QCborArray msg1;
    msg1.append(100);
    msg1.append(1);

    QCborArray msg2;
    msg2.append(110);
    msg2.append(2);

    QByteArray buffer = encodeFrame(msg1) + encodeFrame(msg2);

    // Decode first
    auto r1 = tryDecodeFrame(buffer);
    QVERIFY(r1.has_value());
    QCOMPARE(r1->message.at(0).toInteger(), 100);

    buffer.remove(0, r1->bytesConsumed);

    // Decode second
    auto r2 = tryDecodeFrame(buffer);
    QVERIFY(r2.has_value());
    QCOMPARE(r2->message.at(0).toInteger(), 110);
}

void tst_IpcProtocol::msgTypeEnum_values()
{
    // Verify key enum values match the protocol spec
    QCOMPARE(static_cast<int>(IpcMsgType::GetArchiveListing), 1236);
    QCOMPARE(static_cast<int>(IpcMsgType::CreateArchivePreview), 1237);
    QCOMPARE(static_cast<int>(IpcMsgType::DropArchiveCopy), 1238);
    QCOMPARE(static_cast<int>(IpcMsgType::ExtractArchive), 1239);
    QCOMPARE(static_cast<int>(IpcMsgType::GetMediaInfo), 1275);
    QCOMPARE(static_cast<int>(IpcMsgType::Handshake), 100);
    QCOMPARE(static_cast<int>(IpcMsgType::GetDownloads), 110);
    QCOMPARE(static_cast<int>(IpcMsgType::RenameDownload), 118);
    QCOMPARE(static_cast<int>(IpcMsgType::RenameFiles), 119);
    QCOMPARE(static_cast<int>(IpcMsgType::RenameSharedFile), 245);
    QCOMPARE(static_cast<int>(IpcMsgType::HandshakeOk), 300);
    QCOMPARE(static_cast<int>(IpcMsgType::Result), 301);
    QCOMPARE(static_cast<int>(IpcMsgType::Error), 302);
    QCOMPARE(static_cast<int>(IpcMsgType::PushStatsUpdate), 400);
    QCOMPARE(static_cast<int>(IpcMsgType::PushLogMessage), 450);
    // The Usenet block. A renumber here silently breaks a GUI talking to an
    // older daemon, which is exactly the failure an enum makes invisible.
    QCOMPARE(static_cast<int>(IpcMsgType::GetUsenetQueue), 723);
    QCOMPARE(static_cast<int>(IpcMsgType::ListUsenetArchiveEntries), 729);
    // The BitTorrent block (800-899) and its pushes (950-999).
    QCOMPARE(static_cast<int>(IpcMsgType::GetTorrents), 800);
    QCOMPARE(static_cast<int>(IpcMsgType::AddTorrentFile), 801);
    QCOMPARE(static_cast<int>(IpcMsgType::AddMagnet), 802);
    QCOMPARE(static_cast<int>(IpcMsgType::RemoveTorrent), 803);
    QCOMPARE(static_cast<int>(IpcMsgType::PauseTorrent), 804);
    QCOMPARE(static_cast<int>(IpcMsgType::ResumeTorrent), 805);
    QCOMPARE(static_cast<int>(IpcMsgType::GetTorrentDetails), 806);
    QCOMPARE(static_cast<int>(IpcMsgType::SetTorrentFilePriorities), 807);
    QCOMPARE(static_cast<int>(IpcMsgType::RecheckTorrent), 808);
    QCOMPARE(static_cast<int>(IpcMsgType::ReannounceTorrent), 809);
    QCOMPARE(static_cast<int>(IpcMsgType::SetTorrentOptions), 810);
    QCOMPARE(static_cast<int>(IpcMsgType::AddTorrentTrackers), 811);
    QCOMPARE(static_cast<int>(IpcMsgType::RemoveTorrentTrackers), 812);
    QCOMPARE(static_cast<int>(IpcMsgType::GetTorrentTrackerUrls), 813);
    QCOMPARE(static_cast<int>(IpcMsgType::EditTorrentTrackers), 814);
    QCOMPARE(static_cast<int>(IpcMsgType::SetTorrentOptionsMany), 815);
    QCOMPARE(static_cast<int>(IpcMsgType::GetTorrentOptionsMany), 816);
    QCOMPARE(static_cast<int>(IpcMsgType::ExportTorrent), 817);
    QCOMPARE(static_cast<int>(IpcMsgType::GetBtStatus), 818);
    QCOMPARE(static_cast<int>(IpcMsgType::GetBtStats), 819);
    QCOMPARE(static_cast<int>(IpcMsgType::RenameTorrent), 829);
    QCOMPARE(static_cast<int>(IpcMsgType::PushTorrentAdded), 950);
    QCOMPARE(static_cast<int>(IpcMsgType::PushTorrentUpdate), 951);
    QCOMPARE(static_cast<int>(IpcMsgType::PushTorrentRemoved), 952);
    QCOMPARE(static_cast<int>(IpcMsgType::PushBtStatus), 953);
    QCOMPARE(static_cast<int>(IpcMsgType::PushTorrentFinished), 954);
    QCOMPARE(static_cast<int>(IpcMsgType::CreateTorrent), 820);
    QCOMPARE(static_cast<int>(IpcMsgType::GetCreatedTorrent), 822);
    QCOMPARE(static_cast<int>(IpcMsgType::PushTorrentCreated), 956);
    // ed3k (1000-1049) and its pushes (1050-1099)
    QCOMPARE(static_cast<int>(IpcMsgType::GetEd3kStatus), 1000);
    QCOMPARE(static_cast<int>(IpcMsgType::PushEd3kStatus), 1050);
}

void tst_IpcProtocol::pushGroupOf_masksOnlyRowUpdates()
{
    // Row churn of one list: skipped while that list is off screen
    QCOMPARE(pushGroupOf(IpcMsgType::PushDownloadUpdate), int(PushGroupTransfers));
    QCOMPARE(pushGroupOf(IpcMsgType::PushEd3kDownloads), int(PushGroupTransfers));
    QCOMPARE(pushGroupOf(IpcMsgType::PushSharedFileRemoved), int(PushGroupShared));
    QCOMPARE(pushGroupOf(IpcMsgType::PushTorrentUpdate), int(PushGroupTorrents));
    QCOMPARE(pushGroupOf(IpcMsgType::PushUsenetQueueItem), int(PushGroupUsenet));
    QCOMPARE(pushGroupOf(IpcMsgType::PushProxyCache), int(PushGroupHoster));
    QCOMPARE(pushGroupOf(IpcMsgType::PushHosterUploads), int(PushGroupHoster));
    // password prompts and the grabber's deltas are needed off screen too
    QCOMPARE(pushGroupOf(IpcMsgType::PushHosterItem), 0);
    QCOMPARE(pushGroupOf(IpcMsgType::PushLinkGrabber), 0);
    // What the tray, notifications and log need is never masked
    for (const auto type : {IpcMsgType::PushServerState, IpcMsgType::PushKadUpdate,
                            IpcMsgType::PushStatsUpdate, IpcMsgType::PushNotifierEvent,
                            IpcMsgType::PushLogMessage, IpcMsgType::PushLogBatch,
                            IpcMsgType::PushChatMessage, IpcMsgType::PushDownloadAdded,
                            IpcMsgType::PushTorrentFinished, IpcMsgType::PushUsenetItemFinished,
                            IpcMsgType::PushCoreRestarting})
        QCOMPARE(pushGroupOf(type), 0);
    // Older clients subscribe with 0xFFFF: still everything
    QVERIFY((0xFFFF & PushGroupUsenet) && PushGroupAll == 0xFFFF);
}

// two names of one value: the first handler takes the other's requests (GetEd3kCreditFiles, 1028)
void tst_IpcProtocol::msgTypeEnum_isUnique()
{
    QFile f(QStringLiteral(EMULE_STRINGIFY(EMULE_PROJECT_DATA_DIR) "/../src/ipc/IpcProtocol.h"));
    if (!f.open(QIODevice::ReadOnly))
        QSKIP("no source tree");
    QString text = QString::fromUtf8(f.readAll());
    text = text.mid(text.indexOf(QLatin1StringView("enum class IpcMsgType")));
    text.truncate(text.indexOf(QLatin1StringView("\n};")));
    static const QRegularExpression re(QStringLiteral("^\\s+(\\w+)\\s*=\\s*(\\d+)\\s*,"), QRegularExpression::MultilineOption);
    QHash<int, QString> names;
    for (auto it = re.globalMatch(text); it.hasNext();) {
        const auto m = it.next();
        const int value = m.captured(2).toInt();
        QVERIFY2(!names.contains(value), qPrintable(QStringLiteral("%1 and %2 are both %3").arg(names.value(value), m.captured(1), m.captured(2))));
        names.insert(value, m.captured(1));
    }
    QVERIFY(names.size() > 300);
}

QTEST_GUILESS_MAIN(tst_IpcProtocol)
#include "tst_IpcProtocol.moc"
