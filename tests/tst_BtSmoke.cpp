/// @file tst_BtSmoke.cpp
/// @brief eMule::Bt links and moc runs; the torrent id and the inputs an add takes.

#include "BtIds.h"
#include "BtSession.h"
#include "add/BtAddSource.h"
#include "add/BtWatchFolder.h"
#include "session/BtListenSockets.h"
#include "session/BtSettingsMap.h"
#include "torrent/BtTorrentView.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"

#include <libtorrent/bencode.hpp>
#include <libtorrent/i2p_stream.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session_handle.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/version.hpp>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <QUrl>

using namespace eMule::bt;

class tst_BtSmoke : public QObject {
    Q_OBJECT

private slots:
    void constructs();
    void startStopIsIdempotent();
    void stopWaitsForItsOwnFilesOnly();
    void bindSelectionMapsToInterfaces();
    void blockedStartsPausedThenResumes();
    void listenSocketRules();
    void busyPortMovesOneAddress();
    void rateLimitsAndDemand();
    void ids();
    void magnets();
    void torrentFiles();
    void fileAvailability();
    void inspectTorrentFile();
    void i2pSettingsMap();
    void proxySettingsMap();
    void uploadSlotsMap();
    void chokingAndMixedModeMap();
    void stopWaitsShortlyForTrackers();
    void i2pAddPolicy();
    void defaultTrackersPolicy();
    void defaultTrackersOnAdd();
    void stopAfterMetadataPolicy();
    void i2pPeerAddress();
    void i2pTrackerErrorText();
    void i2pTorrentIsFlagged();
    void i2pModeSwitchesAfterAdd();
    void i2pOnlyStrictInMixedSession();
    void peerFlagsChokeDirection();
    void addDoesNotWait();
    void stopRightAfterAddKeepsIt();
    void categoriesPersistAndRemap();
    void resumeFilesReadOnAWorker();
    void savedDhtNodesOutliveASessionWithout();
    void removeWhileAdding();
    void watchFolderAddsTorrents();
};

void tst_BtSmoke::constructs()
{
    BtSession session;
    QCOMPARE(session.metaObject()->className(), "eMule::bt::BtSession");
    QVERIFY(!session.isRunning());
    QVERIFY(session.torrents().isEmpty());
    QVERIFY(!session.status().running);
    QVERIFY(LIBTORRENT_VERSION_NUM >= 20100);
    // off: adds are refused, not crashed
    QCOMPARE(session.addMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567")).outcome, BtAddOutcome::NotRunning);
}

void tst_BtSmoke::startStopIsIdempotent()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    BtSession session;
    session.start(s);
    QVERIFY(session.isRunning());
    session.start(s);
    QVERIFY(session.isRunning());
    QVERIFY(session.diskIo() != nullptr);
    session.stop();
    QVERIFY(!session.isRunning());
    session.stop();
    QVERIFY(QFile::exists(dir.filePath(QStringLiteral("BT/session.dat"))));
}

// bindAddress pref: libtorrent listens and dials from the bound addresses only
void tst_BtSmoke::bindSelectionMapsToInterfaces()
{
    BtSettings s;
    s.listenPort = 6881;
    QCOMPARE(BtSettingsMap::listenInterfaces(s), std::string("0.0.0.0:6881,[::]:6881"));
    QCOMPARE(BtSettingsMap::outgoingInterfaces(s), std::string());
    QVERIFY(BtSettingsMap::toPack(s).get_bool(libtorrent::settings_pack::enable_lsd));

    s.bindAddresses = {QStringLiteral("10.8.0.2"), QStringLiteral("fd00::2")};
    QCOMPARE(BtSettingsMap::listenInterfaces(s), std::string("10.8.0.2:6881,[fd00::2]:6881"));
    QCOMPARE(BtSettingsMap::outgoingInterfaces(s), std::string("10.8.0.2,fd00::2"));
    const libtorrent::settings_pack p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_str(libtorrent::settings_pack::listen_interfaces), std::string("10.8.0.2:6881,[fd00::2]:6881"));
    // download ACKs must not eat the upload limit (#87)
    QVERIFY(!p.get_bool(libtorrent::settings_pack::rate_limit_ip_overhead));
    // LSD binds 0.0.0.0:6771 regardless: off while bound, unless lsdWhenBound
    QVERIFY(!p.get_bool(libtorrent::settings_pack::enable_lsd));
    s.lsdWhenBound = true;
    QVERIFY(BtSettingsMap::toPack(s).get_bool(libtorrent::settings_pack::enable_lsd));
    s.lsd = false;
    QVERIFY(!BtSettingsMap::toPack(s).get_bool(libtorrent::settings_pack::enable_lsd));

    // blocked: no wildcard fallback
    s.networkBlocked = true;
    QCOMPARE(BtSettingsMap::listenInterfaces(s), std::string());
    QCOMPARE(BtSettingsMap::outgoingInterfaces(s), std::string());
}

// upload slots (#324): unchoke_slots_limit, 0 = no limit (-1)
void tst_BtSmoke::uploadSlotsMap()
{
    BtSettings s;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(libtorrent::settings_pack::unchoke_slots_limit), 20);
    s.maxUploads = 7;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(libtorrent::settings_pack::unchoke_slots_limit), 7);
    s.maxUploads = 0;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(libtorrent::settings_pack::unchoke_slots_limit), -1);
    // no pieces outside the slots
    QCOMPARE(BtSettingsMap::toPack(s).get_int(libtorrent::settings_pack::allowed_fast_set_size), 0);
}

// #330: defaults as qBittorrent, not libtorrent's round robin / peer proportional
void tst_BtSmoke::chokingAndMixedModeMap()
{
    using sp = libtorrent::settings_pack;
    BtSettings s;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::seed_choking_algorithm), int(sp::fastest_upload));
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::mixed_mode_algorithm), int(sp::prefer_tcp));
    s.seedChokingAlgorithm = 0;
    s.mixedModeAlgorithm = 1;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::seed_choking_algorithm), int(sp::round_robin));
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::mixed_mode_algorithm), int(sp::peer_proportional));
    s.seedChokingAlgorithm = 2;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::seed_choking_algorithm), int(sp::anti_leech));
}

// a tracker that never answers "stopped" holds the stop for stopTrackerTimeoutSecs, not 5 s
void tst_BtSmoke::stopWaitsShortlyForTrackers()
{
    using sp = libtorrent::settings_pack;
    BtSettings s;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::stop_tracker_timeout), 2);
    s.stopTrackerTimeoutSecs = 0;
    QCOMPARE(BtSettingsMap::toPack(s).get_int(sp::stop_tracker_timeout), 0);

    // answers "started"; "stopped" comes while stop() blocks this thread, so never answered
    QTcpServer tracker;
    QVERIFY(tracker.listen(QHostAddress::LocalHost));
    int answered = 0;
    connect(&tracker, &QTcpServer::newConnection, this, [&] {
        QTcpSocket* c = tracker.nextPendingConnection();
        connect(c, &QTcpSocket::readyRead, c, [c, &answered] {
            if (!c->readAll().contains("\r\n\r\n"))
                return;
            c->write("HTTP/1.0 200 OK\r\nContent-Length: 27\r\n\r\nd8:intervali1800e5:peers0:e");
            c->disconnectFromHost();
            ++answered;
        });
    });

    QTemporaryDir dir;
    s.stopTrackerTimeoutSecs = 1;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    BtSession session;
    session.start(s);
    const auto added = session.addMagnet(
        QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http://127.0.0.1:%1/announce")
            .arg(tracker.serverPort()));
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY_WITH_TIMEOUT(answered > 0, 10000);
    QTest::qWait(500);   // libtorrent takes the answer
    QElapsedTimer took;
    took.start();
    session.stop();
    const qint64 ms = took.elapsed();
    QVERIFY2(ms >= 500, qPrintable(QStringLiteral("no wait for the tracker: %1 ms").arg(ms)));
    QVERIFY2(ms < 3500, qPrintable(QStringLiteral("stop took %1 ms").arg(ms)));
}

// blocked at start: the session comes up paused, unblocking resumes it
void tst_BtSmoke::blockedStartsPausedThenResumes()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.networkBlocked = true;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    BtSession session;
    session.start(s);
    QVERIFY(session.isRunning());
    s.networkBlocked = false;
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    session.applySettings(s);
    QTRY_VERIFY_WITH_TIMEOUT(session.status().listening, 5000);
    session.stop();
}

// #340: one port per address, from the listen alerts
void tst_BtSmoke::listenSocketRules()
{
    const QString lo = QStringLiteral("127.0.0.1"), v4 = QStringLiteral("192.168.1.5"), v6 = QStringLiteral("2001:db8::5");
    BtListenSockets s;
    QCOMPARE(s.tcpPort(6881), 0);
    QVERIFY(s.opened(lo, 6881, true));
    QCOMPARE(s.tcpPort(6881), 6881);
    QVERIFY(s.opened(v4, 6882, true));
    QVERIFY(!s.opened(v4, 6882, false));   // its UDP socket: no second warning
    QVERIFY(s.opened(v6, 6881, true));
    QCOMPARE(s.tcpPort(6881), 6882);       // IPv4 is the forwarded one
    QVERIFY(s.opened(QStringLiteral("10.0.0.2"), 6881, true));
    QCOMPARE(s.tcpPort(6881), 6881);       // the wanted port when an IPv4 address has it

    QVERIFY(s.opened(v4, 7000, true));     // moved: the old sockets are gone
    QCOMPARE(s.sockets().count(BtListenEndpoint{v4, 6882, false}), 0);
    QVERIFY(!s.opened(v4, 7000, false));
    s.failed(v4, true);                    // accept died: UDP stays
    QCOMPARE(s.sockets().count(BtListenEndpoint{v4, 7000, false}), 1);
    s.failed(v4, false);
    QCOMPARE(s.sockets().count(BtListenEndpoint{v4, 7000, false}), 0);

    s.opened(QStringLiteral("0.0.0.0"), 6881, false);
    s.opened(QStringLiteral("fe80::1%4"), 6881, true);
    s.keepOnly({v6, QStringLiteral("fe80::1%en0")});
    QCOMPARE(s.sockets().size(), 3);       // v6, link-local, wildcard
    QVERIFY(!BtListenSockets::isRoutable(QStringLiteral("fe80::1%4")));
}

void tst_BtSmoke::busyPortMovesOneAddress()
{
    QTcpServer busy;
    QVERIFY(busy.listen(QHostAddress::LocalHost, 0));
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = busy.serverPort();
    s.bindAddresses = {QStringLiteral("127.0.0.1")};
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    BtSession session;
    session.start(s);
    QTRY_VERIFY_WITH_TIMEOUT(session.status().listenPort != 0, 5000);
    const quint16 moved = session.status().listenPort;
    QVERIFY(moved != busy.serverPort());
    QVERIFY(session.listenSockets().contains(BtListenEndpoint{QStringLiteral("127.0.0.1"), moved, true}));
    // blocked: nothing listens
    s.networkBlocked = true;
    session.applySettings(s);
    QVERIFY(!session.status().listening);
    QVERIFY(session.listenSockets().isEmpty());
    // free again: back on the configured port
    const quint16 wanted = busy.serverPort();
    busy.close();
    s.networkBlocked = false;
    session.applySettings(s);
    QTRY_COMPARE_WITH_TIMEOUT(session.status().listenPort, wanted, 5000);
    session.stop();
}

void tst_BtSmoke::rateLimitsAndDemand()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    BtSession session;
    // before start: kept and applied by start()
    session.setRateLimits(100, 50);
    QCOMPARE(session.demand().downActive, false);
    session.start(s);
    QVERIFY(session.isRunning());
    session.setRateLimits(200, 0);
    session.setRateLimits(200, 0);
    // no torrent: nothing asked of either line
    const BtDemand d = session.demand();
    QVERIFY(!d.downActive);
    QVERIFY(!d.upActive);
    QCOMPARE(d.downRate, 0);
    session.stop();
}

void tst_BtSmoke::ids()
{
    BtInfoHash h;
    h.v1 = QByteArray::fromHex("0123456789abcdef0123456789abcdef01234567");
    const QString id = BtIds::idOf(h);
    QCOMPARE(id, QStringLiteral("bt:v1:0123456789ABCDEF0123456789ABCDEF01234567"));
    QVERIFY(BtIds::isTorrentId(id));
    QCOMPARE(BtIds::parse(id)->v1, h.v1);

    // hybrid: the v1 hash is the identity
    h.v2 = QByteArray(32, '\x11');
    QCOMPARE(BtIds::idOf(h), id);
    h.v1.clear();
    QCOMPARE(BtIds::idOf(h), QStringLiteral("bt:v2:") + QString(64, QLatin1Char('1')));
    QCOMPARE(BtIds::parse(BtIds::idOf(h))->v2, h.v2);

    // an ED2K MD4, an NZB id, bad hex, a wrong length
    QVERIFY(!BtIds::isTorrentId(QStringLiteral("0123456789ABCDEF0123456789ABCDEF")));
    QVERIFY(!BtIds::isTorrentId(QStringLiteral("nzb:1234")));
    QVERIFY(!BtIds::isTorrentId(QStringLiteral("bt:v1:0123456789ABCDEF0123456789ABCDEF0123456G")));
    QVERIFY(!BtIds::isTorrentId(QStringLiteral("bt:v1:0123")));
    QVERIFY(BtIds::idOf(BtInfoHash{}).isEmpty());
}

void tst_BtSmoke::magnets()
{
    QVERIFY(BtAddSource::isBtMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=x")));
    QVERIFY(BtAddSource::isBtMagnet(QStringLiteral("  MAGNET:?dn=x&xt=urn:btmh:1220") + QString(64, QLatin1Char('a'))));
    QVERIFY(!BtAddSource::isBtMagnet(QStringLiteral("magnet:?xt=urn:ed2k:31D6CFE0D16AE931B73C59D7E0C089C0&xl=0")));
    QVERIFY(!BtAddSource::isBtMagnet(QStringLiteral("ed2k://|file|a|1|31D6CFE0D16AE931B73C59D7E0C089C0|/")));
    auto ok = BtAddSource::fromMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=hello"));
    QVERIFY(ok.has_value());
    QCOMPARE(QString::fromStdString(ok->name), QStringLiteral("hello"));
    QVERIFY(!BtAddSource::fromMagnet(QStringLiteral("magnet:?xt=urn:btih:zz")).has_value());
    // the id it would be added under (GetTorrentKnownTypes), engine stopped
    QCOMPARE(BtSession::idOf("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=hello"),
             QStringLiteral("bt:v1:0123456789ABCDEF0123456789ABCDEF01234567"));
    QVERIFY(BtSession::idOf("magnet:?xt=urn:btih:zz").isEmpty());
    QVERIFY(BtSession::idOf("not a torrent").isEmpty());

    // an ed3k:file link of a torrent set (torrent.md §7): added as a magnet of its bt=
    const QString hash = QStringLiteral("0123456789abcdef0123456789abcdef01234567");
    const QString link = QStringLiteral("ed3k:file?b3=abc&sz=5&dn=set&bt=") + hash;
    QVERIFY(BtAddSource::isBtMagnet(link));
    QVERIFY(!BtAddSource::isBtMagnet(QStringLiteral("ed3k:file?b3=abc&sz=5")));
    auto fromLink = BtAddSource::fromMagnet(link);
    QVERIFY(fromLink.has_value());
    QCOMPARE(QString::fromStdString(fromLink->name), QStringLiteral("set"));
    QVERIFY(fromLink->info_hashes.has_v1());
    QCOMPARE(BtAddSource::ed3kLinkOf(link), link);
    // a magnet's xs carries it
    const QString withXs = QStringLiteral("magnet:?xt=urn:btih:") + hash + QStringLiteral("&xs=")
                           + QString::fromLatin1(QUrl::toPercentEncoding(link));
    QCOMPARE(BtAddSource::ed3kLinkOf(withXs), link);
    QVERIFY(BtAddSource::ed3kLinkOf(QStringLiteral("magnet:?xt=urn:btih:") + hash).isEmpty());
}

void tst_BtSmoke::torrentFiles()
{
    QVERIFY(!BtAddSource::fromTorrentFile({}).has_value());
    QVERIFY(!BtAddSource::fromTorrentFile(QByteArray("not bencode")).has_value());
    QVERIFY(!BtAddSource::fromTorrentFile(QByteArray("d4:infod4:name1:aee")).has_value());
}

void tst_BtSmoke::fileAvailability()
{
    // a.bin = piece 0, b.bin = pieces 1-2 (16 KiB pieces)
    const QByteArray info = QByteArray("d5:filesl"
                                       "d6:lengthi16384e4:pathl5:a.binee"
                                       "d6:lengthi16385e4:pathl5:b.binee"
                                       "e4:name4:demo12:piece lengthi16384e6:pieces60:")
                            + QByteArray(60, 'x') + QByteArray("e");
    const QByteArray torrent = QByteArray("d4:info") + info + QByteArray("e");
    const lt::add_torrent_params atp =
        lt::load_torrent_buffer(lt::span<char const>(torrent.constData(), torrent.size()));
    QVERIFY(atp.ti && atp.ti->num_pieces() == 3);

    auto rows = BtTorrentView::files(*atp.ti, {}, {}, {2, 0, 1});
    QCOMPARE(rows.size(), 2);
    QCOMPARE(rows.at(0).availability, 1.0);
    QCOMPARE(rows.at(1).availability, 0.5);   // piece 1 missing, piece 2 has a peer

    // the torrent's red buckets: piece 1 is with nobody
    libtorrent::typed_bitfield<libtorrent::piece_index_t> here(3, false);
    here.set_bit(libtorrent::piece_index_t{2});
    QCOMPARE(BtTorrentView::lackMap(here, {2, 0, 1}), QByteArray("\x00\x01\x00", 3));
    QVERIFY(BtTorrentView::lackMap(here, {2, 1, 0}).isEmpty());   // ours lacks nowhere
    QVERIFY(BtTorrentView::lackMap(here, {}).isEmpty());          // counts unknown

    // each file's own pieces: piece 2 is here, piece 1 with nobody
    QBitArray have(3);
    have.setBit(2);
    for (BtFileRow& f : rows)
        BtTorrentView::filePieces(f, atp.ti->layout(), have, {2, 0, 1});
    QCOMPARE(rows.at(0).pieceMap, QByteArray(1, '\0'));
    QVERIFY(rows.at(0).lackMap.isEmpty());
    QCOMPARE(rows.at(1).pieceMap, QByteArray("\x00\xff", 2));
    QCOMPARE(rows.at(1).lackMap, QByteArray("\x01\x00", 2));

    // seeding: libtorrent sends no counts → N/A
    rows = BtTorrentView::files(*atp.ti, {}, {}, {});
    QCOMPARE(rows.at(0).availability, -1.0);
    QCOMPARE(rows.at(1).availability, -1.0);
}

void tst_BtSmoke::inspectTorrentFile()
{
    // v1, two files in a folder, one tracker, a web seed (keys sorted, as bencode wants)
    const QByteArray info = QByteArray("d5:filesl"
                                       "d6:lengthi10e4:pathl3:dir5:a.txtee"
                                       "d6:lengthi20e4:pathl5:b.bineee"
                                       "4:name4:demo12:piece lengthi16384e6:pieces20:")
                            + QByteArray(20, 'x') + QByteArray("e");
    const QByteArray torrent = QByteArray("d8:announce27:http://tracker.example/annc"
                                          "7:comment5:hello10:created by4:test13:creation datei1700000000e"
                                          "4:info")
                             + info + QByteArray("8:url-list19:http://seed.examplee");

    const auto preview = BtSession::inspectTorrentFile(torrent);
    QVERIFY2(preview.has_value(), qPrintable(preview.has_value() ? QString() : preview.error()));
    QCOMPARE(preview->name, QStringLiteral("demo"));
    QCOMPARE(preview->totalSize, 30);
    QCOMPARE(preview->pieceLength, 16384);
    QCOMPARE(preview->pieces, 1);
    QCOMPARE(preview->hashV1.size(), 40);
    QVERIFY(preview->hashV2.isEmpty());
    QVERIFY(preview->id.startsWith(QStringLiteral("bt:v1:")));
    QCOMPARE(preview->comment, QStringLiteral("hello"));
    QCOMPARE(preview->creator, QStringLiteral("test"));
    QCOMPARE(preview->createdAt, 1700000000);
    QCOMPARE(preview->files.size(), 2);
    QCOMPARE(preview->files.at(0).path, QStringLiteral("demo/dir/a.txt"));
    QCOMPARE(preview->files.at(0).size, 10);
    QCOMPARE(preview->files.at(1).path, QStringLiteral("demo/b.bin"));
    QCOMPARE(preview->trackers.size(), 1);
    QCOMPARE(preview->trackers.at(0).url, QStringLiteral("http://tracker.example/annc"));
    // libtorrent ends a multi-file web seed with a slash
    QCOMPARE(preview->webSeeds, QList<QString>{QStringLiteral("http://seed.example/")});

    QVERIFY(!BtSession::inspectTorrentFile(QByteArray("garbage")).has_value());
}

// I2P: SAM only with a bridge, mixed only while on, tunnels clamped. Without a bridge the
// placeholder 127.0.0.1:0, never an empty hostname (.i2p trackers would go to DNS)
void tst_BtSmoke::i2pSettingsMap()
{
    namespace lt = libtorrent;
    const auto placeholder = [](const lt::settings_pack& p) {
        return p.get_str(lt::settings_pack::i2p_hostname) == "127.0.0.1" && p.get_int(lt::settings_pack::i2p_port) == 0;
    };
    BtSettings s;
    lt::settings_pack p = BtSettingsMap::toPack(s);
    QVERIFY(placeholder(p));
    QVERIFY(!p.get_bool(lt::settings_pack::allow_i2p_mixed));
    // default: first working tracker of every tier (#147); on: every tracker (#144)
    QVERIFY(!p.get_bool(lt::settings_pack::announce_to_all_trackers));
    QVERIFY(p.get_bool(lt::settings_pack::announce_to_all_tiers));
    s.announceToAll = true;
    p = BtSettingsMap::toPack(s);
    QVERIFY(p.get_bool(lt::settings_pack::announce_to_all_trackers));
    QVERIFY(p.get_bool(lt::settings_pack::announce_to_all_tiers));
    s.announceToAll = false;

    // on, bridge not ready yet (bundled router starting): still no SAM session
    s.i2pEnabled = true;
    s.i2pMixed = true;
    s.i2pSamHost = QStringLiteral("127.0.0.1");
    p = BtSettingsMap::toPack(s);
    QVERIFY(placeholder(p));
    QVERIFY(p.get_bool(lt::settings_pack::allow_i2p_mixed));

    s.i2pSamPort = 7656;
    s.i2pTunnelLength = 9;
    s.i2pTunnelQuantity = 0;
    p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_str(lt::settings_pack::i2p_hostname), std::string("127.0.0.1"));
    QCOMPARE(p.get_int(lt::settings_pack::i2p_port), 7656);
    QCOMPARE(p.get_int(lt::settings_pack::i2p_inbound_length), 7);
    QCOMPARE(p.get_int(lt::settings_pack::i2p_outbound_quantity), 1);

    // off: an I2P torrent waits instead of going clearnet
    s.i2pEnabled = false;
    p = BtSettingsMap::toPack(s);
    QVERIFY(placeholder(p));
    QVERIFY(!p.get_bool(lt::settings_pack::allow_i2p_mixed));
}

void tst_BtSmoke::proxySettingsMap()
{
    namespace lt = libtorrent;
    BtSettings s;
    lt::settings_pack p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_int(lt::settings_pack::proxy_type), int(lt::settings_pack::none));
    const std::string bootstrap = p.get_str(lt::settings_pack::dht_bootstrap_nodes);
    QVERIFY(!bootstrap.empty());

    // the Proxy page reaches BitTorrent (report 34)
    s.proxyKind = BtSettings::ProxyKind::Socks5;
    s.proxyHost = QStringLiteral("proxy.example");
    s.proxyPort = 1080;
    p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_int(lt::settings_pack::proxy_type), int(lt::settings_pack::socks5));
    QCOMPARE(p.get_str(lt::settings_pack::proxy_hostname), std::string("proxy.example"));
    QCOMPARE(p.get_int(lt::settings_pack::proxy_port), 1080);
    QVERIFY(p.get_bool(lt::settings_pack::proxy_peer_connections));
    QVERIFY(p.get_bool(lt::settings_pack::proxy_tracker_connections));
    QVERIFY(p.get_bool(lt::settings_pack::proxy_hostnames));

    // UDP works, names go around the proxy: only when nothing is saved
    QCOMPARE(p.get_str(lt::settings_pack::dht_bootstrap_nodes), bootstrap);
    QVERIFY(BtSettingsMap::dhtNamesAllowed(s));
    s.dhtLookup = false;
    QVERIFY(!BtSettingsMap::dhtNamesAllowed(s));
    // a torrent's own node list: addresses stay, names would go to the system DNS
    lt::add_torrent_params atp;
    atp.dht_nodes = {{"router.example", 6881}, {"192.0.2.7", 6881}, {"2001:db8::1", 6882}, {"10", 1}};
    BtSettingsMap::dropDhtNames(atp);
    QCOMPARE(atp.dht_nodes.size(), std::size_t(2));
    QCOMPARE(atp.dht_nodes[0].first, std::string("192.0.2.7"));
    QVERIFY(BtSettingsMap::toPack(s).get_str(lt::settings_pack::dht_bootstrap_nodes).empty());
    constexpr qint64 kDay = 86400, kNow = 1000 * kDay;
    QVERIFY(BtSettingsMap::dhtNodesExpired(0, kNow, 30));
    QVERIFY(!BtSettingsMap::dhtNodesExpired(kNow - 29 * kDay, kNow, 30));
    QVERIFY(BtSettingsMap::dhtNodesExpired(kNow - 30 * kDay, kNow, 30));
    QVERIFY(BtSettingsMap::dhtNodesExpired(kNow + 400 * kDay, kNow, 30));
    QVERIFY(BtSettingsMap::dhtNodesExpired(kNow, kNow, 0));

    s.proxyUser = QStringLiteral("u");
    s.proxyPassword = QStringLiteral("pw");
    p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_int(lt::settings_pack::proxy_type), int(lt::settings_pack::socks5_pw));
    QCOMPARE(p.get_str(lt::settings_pack::proxy_username), std::string("u"));

    s.proxyKind = BtSettings::ProxyKind::Http;
    p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_int(lt::settings_pack::proxy_type), int(lt::settings_pack::http_pw));
    // no UDP through it, so no DHT name lookup around it either
    QVERIFY(p.get_str(lt::settings_pack::dht_bootstrap_nodes).empty());

    s.proxyKind = BtSettings::ProxyKind::Socks4;
    p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_int(lt::settings_pack::proxy_type), int(lt::settings_pack::socks4));

    QVERIFY(p.get_str(lt::settings_pack::dht_bootstrap_nodes).empty());

    // no host: off again
    s.proxyHost.clear();
    p = BtSettingsMap::toPack(s);
    QCOMPARE(p.get_str(lt::settings_pack::dht_bootstrap_nodes), bootstrap);
    QCOMPARE(p.get_int(lt::settings_pack::proxy_type), int(lt::settings_pack::none));
}

void tst_BtSmoke::defaultTrackersPolicy()
{
    namespace lt = libtorrent;
    const QString kDef1 = QStringLiteral("udp://default1.example:6969/announce");
    const QString kDef2 = QStringLiteral("http://default2.example/announce");
    const QByteArray info = QByteArray("6:lengthi10e4:name1:a12:piece lengthi16384e6:pieces20:") + QByteArray(20, 'x');
    const QByteArray pub = QByteArray("d8:announce27:http://tracker.example/annc4:infod") + info + QByteArray("ee");
    const QByteArray priv = QByteArray("d8:announce27:http://tracker.example/annc4:infod") + info
                          + QByteArray("7:privatei1eee");
    BtSettings s;

    // empty list (the default): nothing changes, nothing waits
    auto atp = *BtAddSource::fromTorrentFile(pub);
    QVERIFY(!BtAddSource::applyDefaultTrackers(atp, s));
    QCOMPARE(atp.trackers.size(), std::size_t(1));

    // public .torrent: added after its own tracker, own tiers, duplicates skipped
    s.defaultTrackers = {QStringLiteral("http://tracker.example/annc"), kDef1, kDef2};
    atp = *BtAddSource::fromTorrentFile(pub);
    QVERIFY(!BtAddSource::applyDefaultTrackers(atp, s));
    QCOMPARE(atp.trackers.size(), std::size_t(3));
    QCOMPARE(atp.trackers[0], std::string("http://tracker.example/annc"));
    QCOMPARE(atp.trackers[1], kDef1.toStdString());
    QCOMPARE(atp.trackers[2], kDef2.toStdString());
    QCOMPARE(atp.tracker_tiers, (std::vector<int>{0, 1, 2}));

    // private (ALT): none
    atp = *BtAddSource::fromTorrentFile(priv);
    QVERIFY(atp.ti && atp.ti->priv());
    QVERIFY(!BtAddSource::applyDefaultTrackers(atp, s));
    QCOMPARE(atp.trackers.size(), std::size_t(1));

    // I2P torrent: none
    atp = *BtAddSource::fromTorrentFile(pub);
    atp.flags |= lt::torrent_flags::i2p_torrent;
    QVERIFY(!BtAddSource::applyDefaultTrackers(atp, s));
    QCOMPARE(atp.trackers.size(), std::size_t(1));

    // magnet: private unknown, waits for metadata
    atp = *BtAddSource::fromMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"));
    QVERIFY(BtAddSource::applyDefaultTrackers(atp, s));
    QVERIFY(atp.trackers.empty());

    // mixed mode: the I2P trackers stay in tiers after the clearnet defaults
    atp = *BtAddSource::fromTorrentFile(pub);
    atp.trackers.push_back("http://x.example.i2p/a");
    atp.tracker_tiers = {0, 1};
    QVERIFY(!BtAddSource::applyDefaultTrackers(atp, s));
    QCOMPARE(atp.trackers.size(), std::size_t(4));
    QCOMPARE(atp.trackers[1], std::string("http://x.example.i2p/a"));
    QVERIFY(atp.tracker_tiers[1] > atp.tracker_tiers[3]);

    QVERIFY(eMule::Preferences::badAnnounceUrl({kDef1, kDef2}).isEmpty());
    QCOMPARE(eMule::Preferences::badAnnounceUrl({kDef1, QStringLiteral("ftp://x.example/a")}),
             QStringLiteral("ftp://x.example/a"));
    QCOMPARE(eMule::Preferences::badAnnounceUrl({QStringLiteral("not a url")}), QStringLiteral("not a url"));
}

void tst_BtSmoke::defaultTrackersOnAdd()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    s.defaultTrackers = {QStringLiteral("udp://default1.example:6969/announce")};
    BtSession session;
    session.start(s);

    const QByteArray torrent = QByteArray("d8:announce27:http://tracker.example/annc4:infod6:lengthi10e4:name1:a"
                                          "12:piece lengthi16384e6:pieces20:")
                             + QByteArray(20, 'x') + QByteArray("ee");
    const auto added = session.addTorrentFile(torrent, {}, true);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_COMPARE(session.trackers(added.id).size(), 2);

    // a magnet waits for its metadata, on disk across restarts
    const auto mag = session.addMagnet(
        QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Ftracker.example.org%2Fa"),
        {}, true, false);
    QCOMPARE(mag.outcome, BtAddOutcome::Added);
    QTRY_VERIFY(session.options(mag.id).has_value());
    QCOMPARE(session.trackers(mag.id).size(), 1);
    const QString waitFile = QDir(s.stateDir).filePath(QStringLiteral("default-trackers-wait.json"));
    QTRY_VERIFY(QFileInfo::exists(waitFile));

    // removed: the wait goes too
    QVERIFY(session.remove(mag.id, false));
    QTRY_VERIFY(!QFileInfo::exists(waitFile));
    session.stop();
}

void tst_BtSmoke::i2pAddPolicy()
{
    namespace lt = libtorrent;
    const QString magnet = QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Ftracker.example.org%2Fannounce");
    const QString i2pTracker = QStringLiteral("http://tracker.example.i2p/a");
    BtSettings s;
    s.i2pTrackers = {i2pTracker, QStringLiteral("http://second.example.i2p/announce")};

    // off: nothing changes
    auto atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(!BtAddSource::applyI2p(atp, s, std::nullopt));
    QVERIFY(!(atp.flags & lt::torrent_flags::i2p_torrent));
    QCOMPARE(atp.trackers.size(), std::size_t(1));

    // on, not mixed, not asked: a clearnet torrent stays one
    s.i2pEnabled = true;
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(!BtAddSource::applyI2p(atp, s, std::nullopt));
    QCOMPARE(atp.trackers.size(), std::size_t(1));

    // asked: flagged, the I2P trackers in a tier after the torrent's
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(BtAddSource::applyI2p(atp, s, true));
    QVERIFY(atp.flags & lt::torrent_flags::i2p_torrent);
    QCOMPARE(atp.trackers.size(), std::size_t(3));
    QCOMPARE(atp.tracker_tiers.size(), std::size_t(3));
    QCOMPARE(atp.trackers[1], i2pTracker.toStdString());
    QVERIFY(atp.tracker_tiers[1] > atp.tracker_tiers[0]);
    // each in a tier of its own: one shared tier stopped at the first answer
    QVERIFY(atp.tracker_tiers[2] > atp.tracker_tiers[1]);

    // the new-torrent default, and an explicit "no" beating it
    s.i2pOnlyNew = true;
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(BtAddSource::applyI2p(atp, s, std::nullopt));
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(!BtAddSource::applyI2p(atp, s, false));
    s.i2pOnlyNew = false;

    // mixed: magnet with own tracker may be private, list waits for metadata
    s.i2pMixed = true;
    atp = *BtAddSource::fromMagnet(magnet);
    I2pListWait wait;
    QVERIFY(!BtAddSource::applyI2p(atp, s, std::nullopt, &wait));
    QVERIFY(!(atp.flags & lt::torrent_flags::i2p_torrent));
    QCOMPARE(atp.trackers.size(), std::size_t(1));
    QVERIFY(wait.held);

    // mixed, no tracker of its own: can't be a tracker-only private swarm, list at once
    atp = *BtAddSource::fromMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"));
    wait = {};
    QVERIFY(!BtAddSource::applyI2p(atp, s, std::nullopt, &wait));
    QCOMPARE(atp.trackers.size(), std::size_t(2));
    QVERIFY(!wait.held);
    QCOMPARE(wait.added.size(), std::size_t(2));

    // an .i2p tracker of its own makes it an I2P torrent; may be a private one too
    atp = *BtAddSource::fromMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=")
                                   + QString::fromLatin1(QUrl::toPercentEncoding(i2pTracker)));
    wait = {};
    QVERIFY(BtAddSource::applyI2p(atp, s, std::nullopt, &wait));
    QCOMPARE(atp.trackers.size(), std::size_t(1));
    QVERIFY(wait.held);

    // asked for I2P only: no tracker is added twice
    atp = *BtAddSource::fromMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=")
                                   + QString::fromLatin1(QUrl::toPercentEncoding(i2pTracker)));
    QVERIFY(BtAddSource::applyI2p(atp, s, true));
    QCOMPARE(atp.trackers.size(), std::size_t(2));

    QVERIFY(BtAddSource::isI2pTracker("http://opentracker.dg2.i2p:80/a"));
    QVERIFY(BtAddSource::isI2pTracker("http://btrackrqkjp6kgelov5a3uxisis77ofxqt5nvy5hvvtoybjpmq4q.b32.i2p/announce"));
    QVERIFY(!BtAddSource::isI2pTracker("http://tracker.example.org/i2p"));

    // resume data of older runs: the shared I2P tier is spread, clearnet tiers stay
    const std::vector<std::string> urls{"http://a.example.org/a", "http://x.i2p/a", "http://b.example.org/a",
                                        "http://y.i2p/a", "http://z.i2p/a"};
    std::vector<int> tiers{0, 2, 1, 2, 2};
    QVERIFY(BtAddSource::spreadI2pTiers(urls, tiers));
    QCOMPARE(tiers, (std::vector<int>{0, 2, 1, 3, 4}));
    QVERIFY(!BtAddSource::spreadI2pTiers(urls, tiers));
}

void tst_BtSmoke::stopAfterMetadataPolicy()
{
    namespace lt = libtorrent;
    const QString magnet = QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567");
    const QByteArray torrent = QByteArray("d4:infod6:lengthi10e4:name1:a12:piece lengthi16384e6:pieces20:")
                             + QByteArray(20, 'x') + QByteArray("ee");
    BtSettings s;

    // off, not asked: untouched
    auto atp = *BtAddSource::fromMagnet(magnet);
    const auto before = atp.flags;
    QVERIFY(!BtAddSource::applyStopAfterMetadata(atp, s, std::nullopt));
    QCOMPARE(atp.flags, before);

    // asked: a magnet skips every file until its metadata is in, the session stops it then
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(BtAddSource::applyStopAfterMetadata(atp, s, true));
    QVERIFY(atp.flags & lt::torrent_flags::default_dont_download);
    QVERIFY(atp.file_priorities.empty());

    // the default, and an explicit "no" beating it
    s.stopAfterMetadata = true;
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(BtAddSource::applyStopAfterMetadata(atp, s, std::nullopt));
    atp = *BtAddSource::fromMagnet(magnet);
    QVERIFY(!BtAddSource::applyStopAfterMetadata(atp, s, false));
    QVERIFY(!(atp.flags & lt::torrent_flags::default_dont_download));

    // a .torrent has its file list: added paused, nothing left to wait for
    auto file = BtAddSource::fromTorrentFile(torrent);
    QVERIFY2(file.has_value(), qPrintable(file.has_value() ? QString() : file.error()));
    QVERIFY(!BtAddSource::applyStopAfterMetadata(*file, s, std::nullopt));
    QVERIFY(file->flags & lt::torrent_flags::paused);
    QVERIFY(!(file->flags & lt::torrent_flags::auto_managed));
    QVERIFY(!(file->flags & lt::torrent_flags::default_dont_download));
}

void tst_BtSmoke::i2pTrackerErrorText()
{
    namespace lt = libtorrent;
    // report 38: SAM's bare "invalid key" says what it means
    const QString unknown = BtTorrentView::errorText(lt::error_code(lt::i2p_error::invalid_key, lt::i2p_category()));
    QVERIFY(unknown.contains(QStringLiteral("address book")));
    QVERIFY(unknown.contains(QStringLiteral("invalid key")));
    const lt::error_code other = lt::errors::timed_out;
    QCOMPARE(BtTorrentView::errorText(other), QString::fromStdString(other.message()));
}

void tst_BtSmoke::i2pPeerAddress()
{
    libtorrent::sha256_hash h;
    h.clear();
    // 32 zero bytes: 52 'a', the RFC 4648 alphabet in lower case, no padding
    QCOMPARE(BtTorrentView::i2pAddressOf(h), QString(52, QLatin1Char('a')) + QStringLiteral(".b32.i2p"));
    h[0] = std::uint8_t(0xff);
    QVERIFY(BtTorrentView::i2pAddressOf(h).startsWith(QStringLiteral("74")));
}

// asked at add: the row says so, and libtorrent keeps the flag
void tst_BtSmoke::i2pTorrentIsFlagged()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    s.i2pEnabled = true;
    s.i2pTrackers = {QStringLiteral("http://tracker.example.i2p/a")};
    BtSession session;
    session.start(s);
    const auto added = session.addMagnet(QStringLiteral("magnet:?xt=urn:btih:89abcdef0123456789abcdef0123456789abcdef"), {},
                                         true, true);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QVERIFY(session.torrent(added.id)->i2p);
    QCOMPARE(session.trackers(added.id).size(), 1);
    const auto plain = session.addMagnet(QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"), {},
                                         true);
    QVERIFY(!session.torrent(plain.id)->i2p);
    QVERIFY(session.status().i2pEnabled);
    QVERIFY(!session.status().i2pSam);
    session.stop();
}

// Options: flag and I2P trackers follow the mode; I2P only sets the clearnet tracker aside
void tst_BtSmoke::i2pModeSwitchesAfterAdd()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    s.i2pEnabled = true;
    s.i2pTrackers = {QStringLiteral("http://tracker.example.i2p/a")};
    BtSession session;
    session.start(s);
    const auto added = session.addMagnet(
        QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Ftracker.example.org%2Fa"),
        {}, true, false);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY(session.options(added.id).has_value());
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Direct);

    const auto setMode = [&](BtI2pMode m) {
        BtTorrentOptions o = *session.options(added.id);
        o.i2pMode = m;
        QVERIFY(session.setOptions(added.id, o));
    };
    setMode(BtI2pMode::I2pOnly);
    QVERIFY(session.torrent(added.id)->i2p);
    QCOMPARE(session.trackers(added.id).size(), 1);
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::I2pOnly);

    setMode(BtI2pMode::Mixed);
    QVERIFY(!session.torrent(added.id)->i2p);
    QCOMPARE(session.trackers(added.id).size(), 2);
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Mixed);

    // #241: the .i2p tracker made libtorrent set the flag again on load → "I2P only"
    session.stop();
    session.start(s);
    QTRY_VERIFY(session.options(added.id).has_value());
    QVERIFY(!session.torrent(added.id)->i2p);
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Mixed);
    QCOMPARE(session.trackers(added.id).size(), 2);

    setMode(BtI2pMode::Direct);
    QCOMPARE(session.trackers(added.id).size(), 1);
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Direct);
    session.stop();
    session.start(s);
    QTRY_VERIFY(session.options(added.id).has_value());
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Direct);

    // nullopt leaves the mode alone
    setMode(BtI2pMode::I2pOnly);
    BtTorrentOptions keep = *session.options(added.id);
    keep.i2pMode.reset();
    keep.maxPeers = 7;
    QVERIFY(session.setOptions(added.id, keep));
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::I2pOnly);
    session.stop();
}

namespace {

/// the one torrent's flags as its resume file has them
lt::torrent_flags_t resumedFlags(const QString& stateDir)
{
    const QDir resume(QDir(stateDir).filePath(QStringLiteral("resume")));
    const QStringList files = resume.entryList({QStringLiteral("*.fastresume")}, QDir::Files);
    if (files.size() != 1)
        return {};
    QFile f(resume.filePath(files.front()));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QByteArray data = f.readAll();
    lt::error_code ec;
    const lt::add_torrent_params atp = lt::read_resume_data({data.constData(), static_cast<std::ptrdiff_t>(data.size())}, ec);
    return ec ? lt::torrent_flags_t{} : atp.flags;
}

} // namespace

// Mixed session: I2P only per torrent still drops clearnet trackers, web seeds, DHT/PEX/LSD,
// across a restart; another mode brings all of it back
void tst_BtSmoke::i2pOnlyStrictInMixedSession()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    s.i2pEnabled = true;
    s.i2pMixed = true;
    s.i2pTrackers = {QStringLiteral("http://tracker.example.i2p/a")};
    const QString aside = QDir(s.stateDir).filePath(QStringLiteral("i2p-only.json"));
    // PEX stays on: i2p_pex finds I2P peers, the peer gate holds ut_pex off
    const lt::torrent_flags_t off = lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd;
    BtSession session;
    session.start(s);
    const auto added = session.addMagnet(
        QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Ftracker.example.org%2Fa"),
        {}, true, false);
    QCOMPARE(added.outcome, BtAddOutcome::Added);
    QTRY_VERIFY(session.options(added.id).has_value());
    // mixed: the I2P trackers come with it
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Mixed);

    BtTorrentOptions o = *session.options(added.id);
    o.i2pMode = BtI2pMode::I2pOnly;
    QVERIFY(session.setOptions(added.id, o));
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::I2pOnly);
    QCOMPARE(session.trackers(added.id).size(), 1);
    QVERIFY(session.trackers(added.id).front().url.endsWith(QLatin1StringView(".i2p/a")));
    QTRY_VERIFY(QFile::exists(aside));

    // a clearnet tracker added meanwhile waits too
    session.addTrackers(added.id, {QStringLiteral("http://tracker2.example.org/a")});
    QCOMPARE(session.trackers(added.id).size(), 1);

    session.stop();
    QCOMPARE(resumedFlags(s.stateDir) & off, off);
    QVERIFY(!(resumedFlags(s.stateDir) & lt::torrent_flags::disable_pex));
    session.start(s);
    QTRY_VERIFY(session.options(added.id).has_value());
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::I2pOnly);
    QCOMPARE(session.trackers(added.id).size(), 1);

    o = *session.options(added.id);
    o.i2pMode = BtI2pMode::Mixed;
    QVERIFY(session.setOptions(added.id, o));
    QCOMPARE(session.options(added.id)->i2pMode, BtI2pMode::Mixed);
    QCOMPARE(session.trackers(added.id).size(), 3);
    QTRY_VERIFY(!QFile::exists(aside));
    session.stop();
    QCOMPARE(resumedFlags(s.stateDir) & off, lt::torrent_flags_t{});

    // asked for at add: strict from the start
    session.start(s);
    QTRY_VERIFY(session.options(added.id).has_value());
    QVERIFY(session.remove(added.id, false));
    const auto strict = session.addMagnet(
        QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Ftracker.example.org%2Fa"
                       "&ws=http%3A%2F%2Fseed.example.org%2Ff"),
        {}, true, true);
    QCOMPARE(strict.outcome, BtAddOutcome::Added);
    QTRY_VERIFY(session.options(strict.id).has_value());
    QCOMPARE(session.options(strict.id)->i2pMode, BtI2pMode::I2pOnly);
    QCOMPARE(session.trackers(strict.id).size(), 1);
    o = *session.options(strict.id);
    o.i2pMode = BtI2pMode::Direct;
    QVERIFY(session.setOptions(strict.id, o));
    QCOMPARE(session.options(strict.id)->i2pMode, BtI2pMode::Direct);
    QCOMPARE(session.trackers(strict.id).size(), 1);
    QVERIFY(session.trackers(strict.id).front().url.contains(QLatin1StringView("example.org")));
    session.stop();
    QCOMPARE(resumedFlags(s.stateDir) & off, lt::torrent_flags_t{});
}

void tst_BtSmoke::peerFlagsChokeDirection()
{
    namespace lt = libtorrent;
    // choked = we choke them, remote_choked = they choke us (#147)
    lt::peer_info p;
    p.source = {};
    p.flags = lt::peer_info::outgoing_connection;

    // seeding: we upload to them, they choke us, we want nothing
    p.flags |= lt::peer_info::remote_interested | lt::peer_info::remote_choked;
    QCOMPARE(BtTorrentView::peerFlags(p), QStringLiteral("U"));

    // they wait for a slot of ours
    p.flags |= lt::peer_info::choked;
    QCOMPARE(BtTorrentView::peerFlags(p), QStringLiteral("u"));

    // downloading from them, they choke our upload interest away: D
    p.flags = lt::peer_info::outgoing_connection | lt::peer_info::interesting | lt::peer_info::choked;
    QCOMPARE(BtTorrentView::peerFlags(p), QStringLiteral("D"));
    p.flags |= lt::peer_info::remote_choked;
    QCOMPARE(BtTorrentView::peerFlags(p), QStringLiteral("d"));

    // they unchoked us but we want nothing: K; we unchoked them, they want nothing: ?
    p.flags = lt::peer_info::outgoing_connection | lt::peer_info::choked;
    QCOMPARE(BtTorrentView::peerFlags(p), QStringLiteral("K"));
    p.flags = lt::peer_info::outgoing_connection | lt::peer_info::remote_choked;
    QCOMPARE(BtTorrentView::peerFlags(p), QStringLiteral("?"));
}

void tst_BtSmoke::watchFolderAddsTorrents()
{
    QTemporaryDir dir;
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    BtSession session;
    session.start(s);

    const QDir watch(dir.filePath(QStringLiteral("Watch")));
    QVERIFY(QDir().mkpath(watch.path()));
    const auto put = [&watch](const QString& name, const QByteArray& data) {
        QFile f(watch.filePath(name));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(data);
    };
    const QByteArray torrent = QByteArray("d8:announce27:http://tracker.example/annc4:infod6:lengthi10e4:name1:a"
                                          "12:piece lengthi16384e6:pieces20:")
                             + QByteArray(20, 'x') + QByteArray("ee");
    put(QStringLiteral("a.torrent"), torrent);
    put(QStringLiteral("b.torrent"), torrent);   // the same torrent: a duplicate, not a failure
    put(QStringLiteral("bad.torrent"), "not bencoded");
    put(QStringLiteral("note.txt"), "left alone");

    BtWatchFolder folder(&session);
    folder.setDirectory(watch.path());
    folder.applyPreferences();   // first sight only: may still be written
    QVERIFY(!QFileInfo::exists(watch.filePath(QStringLiteral("_processed/a.torrent"))));
    QTest::qWait(eMule::WatchFolder::kSettleMs + 200);
    folder.scan();

    QVERIFY(QFileInfo::exists(watch.filePath(QStringLiteral("_processed/a.torrent"))));
    QVERIFY(QFileInfo::exists(watch.filePath(QStringLiteral("_processed/b.torrent"))));
    QVERIFY(QFileInfo::exists(watch.filePath(QStringLiteral("_failed/bad.torrent"))));
    QVERIFY(QFileInfo::exists(watch.filePath(QStringLiteral("note.txt"))));
    QCOMPARE(session.torrents().size(), qsizetype(1));
    session.stop();
}

QTEST_GUILESS_MAIN(tst_BtSmoke)

namespace {
BtSettings quietSettings(const QTemporaryDir& dir)
{
    BtSettings s;
    s.listenPort = 0;
    s.dht = false;
    s.lsd = false;
    s.stateDir = dir.filePath(QStringLiteral("BT"));
    s.downloadDir = dir.filePath(QStringLiteral("Incoming"));
    return s;
}
const QString kMagnet = QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&tr=http%3A%2F%2Ftracker.example%2Fa");
const QString kMagnet2 = QStringLiteral("magnet:?xt=urn:btih:89abcdef0123456789abcdef0123456789abcdef&tr=http%3A%2F%2Ftracker.example%2Fa");
} // namespace

// the row is there at once, torrentAdded follows with libtorrent's answer
void tst_BtSmoke::addDoesNotWait()
{
    QTemporaryDir dir;
    BtSession session;
    session.start(quietSettings(dir));
    QSignalSpy added(&session, &BtSession::torrentAdded);
    const auto r = session.addMagnet(kMagnet, {}, true);
    QCOMPARE(r.outcome, BtAddOutcome::Added);
    QVERIFY(session.torrent(r.id).has_value());
    QCOMPARE(session.trackers(r.id).size(), 1);
    QCOMPARE(session.addMagnet(kMagnet, {}, true).outcome, BtAddOutcome::Duplicate);
    QTRY_COMPARE(added.count(), 1);
    QCOMPARE(added.first().first().toString(), r.id);
    QCOMPARE(session.addMagnet(kMagnet, {}, true).outcome, BtAddOutcome::Duplicate);
    session.stop();
}

// stopped before the add_torrent_alert came: resume data all the same
void tst_BtSmoke::stopRightAfterAddKeepsIt()
{
    QTemporaryDir dir;
    QString id;
    {
        BtSession session;
        session.start(quietSettings(dir));
        id = session.addMagnet(kMagnet, {}, true).id;
        session.stop();
    }
    BtSession again;
    again.start(quietSettings(dir));
    QTRY_VERIFY(again.torrent(id).has_value());
    again.stop();
}

// download categories: on the row, across a restart, renumbered running and stopped, dropped on remove
void tst_BtSmoke::categoriesPersistAndRemap()
{
    QTemporaryDir dir;
    const QString stateDir = quietSettings(dir).stateDir;
    QString id;
    {
        BtSession session;
        session.start(quietSettings(dir));
        id = session.addMagnet(kMagnet, {}, true).id;
        QVERIFY(!id.isEmpty());
        QVERIFY(!session.setCategory(QStringLiteral("bt:v1:0000000000000000000000000000000000000000"), 1));
        QSignalSpy changed(&session, &BtSession::torrentChanged);
        QVERIFY(session.setCategory(id, 3));
        QCOMPARE(changed.count(), 1);
        QTRY_VERIFY(session.torrent(id).has_value());
        QCOMPARE(session.torrent(id)->category, 3);
        QCOMPARE(session.torrents().value(0).category, 3);
        // 3 moved to 2 while running
        session.remapCategories([](int c) { return c == 3 ? 2 : c; });
        QCOMPARE(session.torrent(id)->category, 2);
        session.stop();
    }
    {
        // renumbered while the files are still read on the worker: 2 -> 4 -> 2
        BtSession late;
        late.setBackgroundResumeReads(true);
        late.start(quietSettings(dir));
        QVERIFY(late.isResuming(id));
        late.remapCategories([](int c) { return c == 2 ? 4 : c; });
        QTRY_VERIFY(late.torrent(id).has_value());
        QCOMPARE(late.torrent(id)->category, 4);
        late.remapCategories([](int c) { return c == 4 ? 2 : c; });
        late.stop();
    }
    // stopped: the file is renumbered, 2 -> 5
    BtSession::remapCategoriesOnDisk(stateDir, [](int c) { return c == 2 ? 5 : c; });
    {
        BtSession again;
        again.start(quietSettings(dir));
        QTRY_VERIFY(again.torrent(id).has_value());
        QCOMPARE(again.torrent(id)->category, 5);
        // a deleted category: none
        again.remapCategories([](int) { return 0; });
        QCOMPARE(again.torrent(id)->category, 0);
        QVERIFY(again.setCategory(id, 1));
        QVERIFY(again.remove(id, false));
        eMule::BackgroundFileWriter::instance().flush();
        QVERIFY(!QFileInfo::exists(QDir(stateDir).filePath(QStringLiteral("categories.json"))));
        again.stop();
    }
}

// a hoster file stuck on a cloud mount held the stop, and every save after it, for 67 s
void tst_BtSmoke::stopWaitsForItsOwnFilesOnly()
{
    QTemporaryDir dir;
    QTemporaryDir other;
    BtSession session;
    session.start(quietSettings(dir));
    QSemaphore stuck;
    std::atomic<bool> landed{false};
    eMule::BackgroundFileWriter::instance().write(other.filePath(QStringLiteral("a.hoster.part.hash")), "x",
                                                  [&](const QString&, const QByteArray&) {
        (void)stuck.tryAcquire(1, 30'000);
        landed = true;
        return true;
    });
    session.stop();
    const bool before = landed.load();
    stuck.release();
    eMule::BackgroundFileWriter::instance().flush();
    QVERIFY(!before);
    QVERIFY(landed.load());
}

// the daemon's start: resume files, sidecars and session.dat read on a worker, every id
// resuming until then
void tst_BtSmoke::resumeFilesReadOnAWorker()
{
    QTemporaryDir dir;
    const QString stops = QDir(quietSettings(dir).stateDir).filePath(QStringLiteral("stop-after-metadata.json"));
    const auto stopIds = [&stops] {
        eMule::BackgroundFileWriter::instance().flush();
        QFile f(stops);
        QStringList ids;
        if (f.open(QIODevice::ReadOnly))
            for (const QJsonValue& v : QJsonDocument::fromJson(f.readAll()).array())
                ids << v.toString();
        ids.sort();
        return ids;
    };
    QString id;
    {
        BtSession session;
        session.start(quietSettings(dir));
        id = session.addMagnet(kMagnet, {}, true, std::nullopt, true).id;
        session.stop();
    }
    QCOMPARE(stopIds(), QStringList{id});
    QString id2;
    {
        // stopped before the read came back: the files stay, a sidecar entry added
        // meanwhile joins those on disk
        BtSession early;
        early.setBackgroundResumeReads(true);
        early.start(quietSettings(dir));
        QVERIFY(early.isRunning());
        QVERIFY(early.isResuming(id));
        id2 = early.addMagnet(kMagnet2, {}, true, std::nullopt, true).id;
        QVERIFY(!id2.isEmpty());
        early.stop();
        QVERIFY(!early.isResuming(id));
    }
    QStringList both{id, id2};
    both.sort();
    QCOMPARE(stopIds(), both);
    BtSession again;
    again.setBackgroundResumeReads(true);
    again.start(quietSettings(dir));
    QVERIFY(again.isResuming(id));
    // listed on disk, not read yet: a second add must not replace it
    QCOMPARE(again.addMagnet(kMagnet, {}, true).outcome, BtAddOutcome::Duplicate);
    QTRY_VERIFY(again.torrent(id).has_value());
    QTRY_VERIFY(again.torrent(id2).has_value());
    again.stop();
    QCOMPARE(stopIds(), both);
}

// was: rewritten at each stop, empty with the DHT off; the stamp tells the nodes' age
void tst_BtSmoke::savedDhtNodesOutliveASessionWithout()
{
    namespace lt = libtorrent;
    QTemporaryDir dir;
    const BtSettings s = quietSettings(dir);   // DHT off
    QVERIFY(QDir().mkpath(s.stateDir));
    lt::session_params params;
    params.dht_state.nodes.push_back({lt::make_address("203.0.113.7"), 6881});
    lt::entry e = lt::write_session_params(params, lt::session_handle::save_dht_state);
    e["eMuleQt-dht-seen"] = 1700000000;
    std::vector<char> raw;
    lt::bencode(std::back_inserter(raw), e);
    const QByteArray saved(raw.data(), qsizetype(raw.size()));
    const QString path = QDir(s.stateDir).filePath(QStringLiteral("session.dat"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly) && f.write(saved) == saved.size());
    f.close();
    for (const bool background : {false, true}) {
        BtSession session;
        session.setBackgroundResumeReads(background);
        session.start(s);
        QVERIFY(session.isRunning());
        session.stop();
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), saved);
        f.close();
    }
}

// removed before libtorrent had it: gone, also after its answer and a restart
void tst_BtSmoke::removeWhileAdding()
{
    QTemporaryDir dir;
    BtSession session;
    session.start(quietSettings(dir));
    QSignalSpy added(&session, &BtSession::torrentAdded);
    QSignalSpy removed(&session, &BtSession::torrentRemoved);
    const QString id = session.addMagnet(kMagnet, {}, true).id;
    QVERIFY(session.remove(id, false));
    QCOMPARE(removed.count(), 1);
    QVERIFY(!session.torrent(id));
    QTest::qWait(500);   // libtorrent's answer comes and goes
    QCOMPARE(added.count(), 0);
    QVERIFY(!session.torrent(id));
    // listed again: a new add, not a duplicate
    QCOMPARE(session.addMagnet(kMagnet, {}, true).outcome, BtAddOutcome::Added);
    QTRY_COMPARE(added.count(), 1);
    session.stop();
}

#include "tst_BtSmoke.moc"
