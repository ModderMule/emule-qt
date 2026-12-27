/// @file tst_Ed3kUploads.cpp
/// @brief The ed3k upload queue view (Ed3kUploads, Ed3kUploadsBridge): the queue events as
/// rows, observed only (never handled); real nodes on loopback: a file of A fetched by three
/// nodes over two slots shows holders and a waiting node (the engine's rank and address,
/// queueList), named, and the rows end. The anonymous node's queue (hops.md §1): its rows by
/// key, no address, "Anonymous" in GetUploads; stats of both nodes summed while hiding.

#include "Ed3kJoinBase.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"
#include "Ed3kUploads.h"
#include "Ed3kUploadsBridge.h"

#include <QCborMap>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTimer>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>

using namespace eMule;
using namespace eMule::ed3k;

namespace {

constexpr std::uint64_t kBlock = 256 * 1024;

QByteArray payload(int size, int seed = 0)
{
    QByteArray data(size, Qt::Uninitialized);
    for (int i = 0; i < size; ++i)
        data[i] = char((i * 13 + (i >> 7) * 3 + seed * 29) & 0xFF);
    return data;
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

class FakeSource final : public SharedFileSource {
public:
    std::vector<SharedEntry> entries;
    std::vector<SharedEntry> files() const override { return entries; }
    std::optional<SharedEntry> find(const QByteArray& md4) const override
    {
        for (const auto& e : entries)
            if (e.md4 == md4)
                return e;
        return std::nullopt;
    }
};

/// A downloader: fetches a root into memory over the base's download path.
class Fetcher final : public Ed3kJoinBase {
public:
    QByteArray got;

    Fetcher(Ed3kSession& s, const QString& dir) : Ed3kJoinBase(s, dir, QStringLiteral("fetch"), nullptr) {}
    void start() override { beginStart(); }
    void stop() override { closeAll(); }
    bool fetch(const ::ed3k::Root& root, std::uint64_t size, const ::ed3k::Source& from)
    {
        if (!fetchBlob(root, size, QStringLiteral("t"), 0))
            return false;
        addSource(root, from);
        return true;
    }

protected:
    std::vector<std::uint64_t> wantedBlocks(const Download&) const override { return {}; }
    void onFileBlock(const Download&, const ::ed3k::event::Block&) override {}
    void onBlobFetched(const QString&, int, const ::ed3k::Root&, const QByteArray& data) override { got = data; }
    std::optional<FileRead> sharedRead(const Shared&, std::uint64_t, std::uint32_t) const override { return std::nullopt; }
    bool hasOwner(const QString&) const override { return false; }
    void saveOwner(const QString&) override {}
};

Ed3kSettings loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    return s;
}

::ed3k::Source sourceOf(const Ed3kSession& s)
{
    return ::ed3k::Source{*s.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, s.udpPort()), std::nullopt, {}};
}

::ed3k::NodeId node(std::uint8_t b)
{
    ::ed3k::NodeId n;
    n.bytes.fill(b);
    return n;
}

} // namespace

class tst_Ed3kUploads : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void eventsBecomeRowsAndStayUnhandled();
    void aPlaceAtThePeerCountsToo();
    void proxyRowsAreMarked();
    void sentBytesAreToldOnce();
    void aQueueOfRealNodesShowsAndEnds();
    void anonymousRowsAreKeptApart();
    void statsSumBothNodesWhileHiding();
};

void tst_Ed3kUploads::cleanup()
{
    Ed3kUploadsBridge::setUploads(nullptr);
    // no node: nothing forwarded, no relay partners
    QVERIFY(!Ed3kUploadsBridge::forwarding().value(QStringLiteral("running")).toBool());
    QCborArray known;
    Ed3kUploadsBridge::appendKnown(known);
    QVERIFY(known.isEmpty());
}

void tst_Ed3kUploads::eventsBecomeRowsAndStayUnhandled()
{
    namespace e = ::ed3k::event;
    Ed3kSession s;   // not started: the events by hand
    Ed3kUploads up(s);
    ::ed3k::Root root;
    root.bytes.fill(7);
    up.setNameLookup([root](const ::ed3k::Root& r) -> std::optional<std::pair<QString, std::uint64_t>> {
        if (r == root)
            return std::pair{QStringLiteral("film.mkv"), std::uint64_t(1234)};
        return std::nullopt;
    });
    QSignalSpy changed(&up, &Ed3kUploads::changed);
    std::uint64_t ended = 0;
    connect(&up, &Ed3kUploads::turnEnded, this, [&](const ::ed3k::Root& r, std::uint64_t n) { ended += r == root ? n : 0; });
    const auto send = [&s](const ::ed3k::Event& ev) {
        bool handled = false;
        emit s.eventPolled(ev, &handled);
        return handled;
    };
    // two ask: both wait, the first is place 1; nobody marks them handled here
    QVERIFY(!send(e::FileRequested{node(1), root, std::nullopt, true, false, true}));
    QVERIFY(!send(e::FileRequested{node(2), root, std::nullopt, true, false, true}));
    QCOMPARE(up.waiting().size(), std::size_t(2));
    QCOMPARE(up.waiting().front().node, node(1));
    QCOMPARE(up.waiting().front().place, 1);
    QCOMPARE(up.waiting().front().fileName, QStringLiteral("film.mkv"));
    QCOMPARE(up.waiting().front().fileSize, std::uint64_t(1234));
    // node 1's blocks go out: it holds a slot, with the bytes of the turn
    QVERIFY(!send(e::SlotUsed{node(1), 300'000, false}));
    QCOMPARE(up.uploading().size(), std::size_t(1));
    QCOMPARE(up.uploading().front().bytes, std::uint64_t(300'000));
    QCOMPARE(up.waiting().size(), std::size_t(1));
    QCOMPARE(up.waiting().front().place, 1);
    // the Speed column: the turn's bytes over time (0 until two samples 0.5 s apart)
    QCOMPARE(up.uploading().front().rate, std::uint64_t(0));
    QTest::qWait(600);
    QVERIFY(!send(e::SlotUsed{node(1), 600'000, false}));
    const std::uint64_t rate = up.uploading().front().rate;
    QVERIFY2(rate > 300'000 && rate <= 500'000, qPrintable(QString::number(rate)));
    // a failed offer leaves node 2 waiting; its queue entry ends: gone
    QVERIFY(!send(e::SlotOfferResult{node(2), false}));
    QCOMPARE(up.waiting().size(), std::size_t(1));
    QVERIFY(!send(e::QueueEntryEnded{node(2)}));
    QVERIFY(up.waiting().empty());
    // the slot ends
    QVERIFY(!send(e::SlotEnded{node(1), ::ed3k::SlotEnd::Taken, 300'000}));
    QCOMPARE(up.size(), std::size_t(0));
    QCOMPARE(ended, std::uint64_t(300'000));
    QVERIFY(changed.count() >= 5);

    // GetUploads' rows
    QVERIFY(!send(e::FileRequested{node(3), root, std::nullopt, true, true, true}));
    Ed3kUploadsBridge::setUploads(&up);
    QCborArray uploading, waiting;
    Ed3kUploadsBridge::appendRows(uploading, waiting);
    QCOMPARE(uploading.size(), 0);
    QCOMPARE(waiting.size(), 1);
    const QCborMap row = waiting.at(0).toMap();
    QCOMPARE(row.value(QStringLiteral("network")).toString(), QStringLiteral("ed3k"));
    QCOMPARE(row.value(QStringLiteral("uploadState")).toString(), QStringLiteral("OnQueue"));
    QCOMPARE(row.value(QStringLiteral("userHash")).toString(), QStringLiteral("03").repeated(16));
    QCOMPARE(row.value(QStringLiteral("uploadFileName")).toString(), QStringLiteral("film.mkv"));
    QCOMPARE(row.value(QStringLiteral("queueRank")).toInteger(), 1);
    QVERIFY(row.value(QStringLiteral("lan")).toBool());
    QVERIFY(!row.contains(QStringLiteral("upStatus")));   // have not told: no bar
    // Known Clients has the queue's nodes too (was: relay partners only)
    QCborArray known;
    Ed3kUploadsBridge::appendKnown(known);
    QCOMPARE(known.size(), 1);
    QCOMPARE(known.at(0).toMap().value(QStringLiteral("userHash")).toString(), QStringLiteral("03").repeated(16));
    QCOMPARE(known.at(0).toMap().value(QStringLiteral("uploadState")).toString(), QStringLiteral("OnQueue"));
    // a later FileRequest tells have: the bar; one without it leaves it
    const auto barOf = [&]() {
        QCborArray u, w;
        Ed3kUploadsBridge::appendRows(u, w);
        return w.at(0).toMap();
    };
    QVERIFY(!send(e::FileRequested{node(3), root, std::vector<std::uint8_t>{0x01}, false, true, false}));
    QVERIFY(!send(e::FileRequested{node(3), root, std::nullopt, false, true, false}));
    const QCborMap told = barOf();
    QCOMPARE(told.value(QStringLiteral("upPartCount")).toInteger(), 1);
    const QCborMap bar = told.value(QStringLiteral("upStatus")).toMap();
    QCOMPARE(bar.value(QStringLiteral("partSize")).toInteger(), 4 * 1024 * 1024);
    QCOMPARE(bar.value(QStringLiteral("fileSize")).toInteger(), 1234);
    QCOMPARE(bar.value(QStringLiteral("parts")).toByteArray(), QByteArray(1, '\x01'));

    // GetClientDetails: "ed3k:<node>" finds the row, keyed back; other keys and nodes don't
    const QString key = QStringLiteral("ed3k:") + QStringLiteral("03").repeated(16);
    QVERIFY(Ed3kUploadsBridge::isDetailsKey(key));
    QVERIFY(!Ed3kUploadsBridge::isDetailsKey(QStringLiteral("03").repeated(16)));
    const auto d = Ed3kUploadsBridge::details(key);
    QVERIFY(d);
    QCOMPARE(d->value(QStringLiteral("userHash")).toString(), key);
    QCOMPARE(d->value(QStringLiteral("nodeId")).toString(), QStringLiteral("03").repeated(16));
    QCOMPARE(d->value(QStringLiteral("uploadFileName")).toString(), QStringLiteral("film.mkv"));
    QVERIFY(!d->value(QStringLiteral("anonymous")).toBool());
    QVERIFY(!Ed3kUploadsBridge::details(QStringLiteral("ed3k:anon:") + QStringLiteral("03").repeated(16)));
    QVERIFY(!Ed3kUploadsBridge::details(QStringLiteral("ed3k:") + QStringLiteral("04").repeated(16)));
    QVERIFY(!Ed3kUploadsBridge::details(QStringLiteral("ed3k:zz")));
    // a node byte >= 0x80 (most real IDs): was compared as signed char, never found
    QVERIFY(!send(e::FileRequested{node(0xe2), root, std::nullopt, true, true, true}));
    const auto high = Ed3kUploadsBridge::details(QStringLiteral("ed3k:") + QStringLiteral("e2").repeated(16));
    QVERIFY(high);
    QCOMPARE(high->value(QStringLiteral("nodeId")).toString(), QStringLiteral("e2").repeated(16));
}

// Protocol.md §14.4: this client waits or holds a slot at the peer (the other direction)
void tst_Ed3kUploads::aPlaceAtThePeerCountsToo()
{
    namespace e = ::ed3k::event;
    Ed3kSession s;
    Ed3kUploads up(s);
    const auto send = [&s](const ::ed3k::Event& ev) {
        bool handled = false;
        emit s.eventPolled(ev, &handled);
        return handled;
    };
    std::array<std::uint8_t, 12> five{};
    five.fill(5);
    std::array<std::uint8_t, 12> six{};
    six.fill(6);
    e::FileStatus st{};
    st.stream = 40;
    st.node = node(5);
    st.usable = true;
    QVERIFY(!up.hasPlaceAtNodeStarting(five));
    QVERIFY(!send(st));
    QVERIFY(up.hasPlaceAtNodeStarting(five));
    QVERIFY(!up.hasPlaceAtNodeStarting(six) && !up.hasNodeStarting(five));
    // a second file there: the place goes with the last stream
    st.stream = 41;
    send(st);
    send(e::StreamClosed{40, {}, node(5), ::ed3k::Closed::Replaced, 0});
    QVERIFY(up.hasPlaceAtNodeStarting(five));
    // connection lost: eD2K is the fallback meanwhile
    send(e::QueueRank{41, UINT32_MAX, 5});
    QVERIFY(!up.hasPlaceAtNodeStarting(five));
    send(e::QueueRank{41, 3, 0});
    QVERIFY(up.hasPlaceAtNodeStarting(five));
    send(e::StreamClosed{41, {}, node(5), ::ed3k::Closed::Lost, 0});
    QVERIFY(!up.hasPlaceAtNodeStarting(five));
    // the peer lacks the file
    st.usable = false;
    send(st);
    QVERIFY(!up.hasPlaceAtNodeStarting(five));
}

// sent(): what each event adds, for the file asked for then
void tst_Ed3kUploads::sentBytesAreToldOnce()
{
    namespace e = ::ed3k::event;
    Ed3kSession s;
    Ed3kUploads up(s);
    ::ed3k::Root a, b;
    a.bytes.fill(7);
    b.bytes.fill(9);
    std::map<::ed3k::Root, std::uint64_t> got;
    connect(&up, &Ed3kUploads::sent, this, [&](const ::ed3k::Root& r, const ::ed3k::NodeId& n, std::uint64_t bytes) {
        QCOMPARE(n, node(1));
        got[r] += bytes;
    });
    const auto send = [&s](const ::ed3k::Event& ev) {
        bool handled = false;
        emit s.eventPolled(ev, &handled);
    };
    send(e::FileRequested{node(1), a, std::nullopt, true, false, true});
    send(e::SlotUsed{node(1), 100, false});
    send(e::SlotUsed{node(1), 250, false});
    send(e::SlotUsed{node(1), 250, true});   // due: nothing more
    QCOMPARE(got[a], std::uint64_t(250));
    // another file in the same turn
    send(e::FileRequested{node(1), b, std::nullopt, true, false, false});
    send(e::SlotUsed{node(1), 300, false});
    send(e::SlotEnded{node(1), {}, 320});
    QCOMPARE(got[a], std::uint64_t(250));
    QCOMPARE(got[b], std::uint64_t(70));
    // a new turn counts from 0
    send(e::FileRequested{node(1), b, std::nullopt, true, false, true});
    send(e::SlotUsed{node(1), 40, false});
    QCOMPARE(got[b], std::uint64_t(110));
}

// a hoster proxy stream (root = link id): marked, named by the proxy when no shared file is
void tst_Ed3kUploads::proxyRowsAreMarked()
{
    namespace e = ::ed3k::event;
    Ed3kSession s;
    Ed3kUploads up(s);
    ::ed3k::Root shared, link;
    shared.bytes.fill(7);
    link.bytes.fill(9);
    up.setNameLookup([shared](const ::ed3k::Root& r) -> std::optional<std::pair<QString, std::uint64_t>> {
        return r == shared ? std::optional(std::pair{QStringLiteral("film.mkv"), std::uint64_t(1234)}) : std::nullopt;
    });
    up.setProxyLookup([link](const ::ed3k::Root& r) -> std::optional<std::pair<QString, std::uint64_t>> {
        return r == link ? std::optional(std::pair{QStringLiteral("hosted.zip"), std::uint64_t(5678)}) : std::nullopt;
    });
    const auto send = [&s](const ::ed3k::Event& ev) {
        bool handled = false;
        emit s.eventPolled(ev, &handled);
    };
    send(e::FileRequested{node(1), shared, std::nullopt, true, false, true});
    send(e::FileRequested{node(2), link, std::nullopt, true, false, true});
    const auto rows = up.waiting();
    QCOMPARE(rows.size(), std::size_t(2));
    QVERIFY(!rows[0].proxy);
    QVERIFY(rows[1].proxy);
    QCOMPARE(rows[1].fileName, QStringLiteral("hosted.zip"));
    QCOMPARE(rows[1].fileSize, std::uint64_t(5678));

    Ed3kUploadsBridge::setUploads(&up);
    QCborArray uploading, waiting;
    Ed3kUploadsBridge::appendRows(uploading, waiting);
    QCOMPARE(waiting.size(), 2);
    QVERIFY(!waiting.at(0).toMap().value(QStringLiteral("proxy")).toBool());
    QVERIFY(waiting.at(1).toMap().value(QStringLiteral("proxy")).toBool());
    // the node asks for a shared file next: no longer a proxy row
    send(e::FileRequested{node(2), shared, std::nullopt, true, false, false});
    QVERIFY(!up.waiting()[1].proxy);
    QCOMPARE(up.waiting()[1].fileName, QStringLiteral("film.mkv"));
}

void tst_Ed3kUploads::aQueueOfRealNodesShowsAndEnds()
{
    const QByteArray data = payload(int(8 * kBlock + 77), 4);
    QTemporaryDir da, db, dc, dd;
    QVERIFY(da.isValid() && db.isValid() && dc.isValid() && dd.isValid());
    const QString path = QDir(da.path()).filePath(QStringLiteral("q.bin"));
    QVERIFY(writeFile(path, data));

    Ed3kSession a, b, c, d;
    QVERIFY(a.start(loopback(da.path())));
    Ed3kSettings named_b = loopback(db.path());
    named_b.nick = QStringLiteral("bob");
    QVERIFY(b.start(named_b));
    QVERIFY(c.start(loopback(dc.path())));
    QVERIFY(d.start(loopback(dd.path())));
    a.setUploadSlots(2);
    FakeSource src;
    const QByteArray md4(16, char(0x71));
    src.entries.push_back(SharedEntry{md4, path, QStringLiteral("q.bin"), std::uint64_t(data.size())});
    Ed3kShared shared(a, src, da.path());
    QSignalSpy spy(&shared, &Ed3kShared::fileShared);
    shared.start();
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 20000);
    const auto root = *shared.rootOf(md4);

    Ed3kUploads up(a);
    up.setNameLookup([&shared](const ::ed3k::Root& r) -> std::optional<std::pair<QString, std::uint64_t>> {
        const auto e = shared.entryOfRoot(r);
        return e ? std::optional(std::pair{e->name, e->size}) : std::nullopt;
    });
    std::size_t mostHolding = 0;
    bool sawWaiting = false;
    bool named = false;
    bool rankedWithAddress = false;   // the engine's queueList: rank and endpoint
    bool holderWithAddress = false;
    bool peerAtMatched = false;   // hasPeerAt: address + root of a holder
    bool sawNick = false;   // Hello.nick of b
    bool sawSentBar = false;   // a holder's Upload Status bar: blocks sent, as eD2K draws them
    QCborMap waitingRow;
    connect(&up, &Ed3kUploads::changed, this, [&] {
        const auto h = up.uploading();
        const auto w = up.waiting();
        mostHolding = std::max(mostHolding, h.size());
        sawWaiting = sawWaiting || !w.empty();
        for (const auto& r : h) {
            sawNick = sawNick || r.nick == QStringLiteral("bob");
            named = named || (r.fileName == QStringLiteral("q.bin") && r.fileSize == std::uint64_t(data.size()));
            holderWithAddress = holderWithAddress || (r.address == QStringLiteral("127.0.0.1") && r.port != 0);
            // §14.4 fallback: same address, same file; another file never
            if (r.address == QStringLiteral("127.0.0.1")) {
                ::ed3k::Root other = root;
                other.bytes[0] ^= 0xFF;
                peerAtMatched = peerAtMatched || (up.hasPeerAt(QHostAddress(QStringLiteral("::ffff:127.0.0.1")), root)
                                                  && !up.hasPeerAt(QHostAddress::LocalHost, other)
                                                  && !up.hasPeerAt(QHostAddress(QStringLiteral("127.0.0.2")), root));
            }
            if (!sawSentBar && !r.sent.empty()) {
                Ed3kUploadsBridge::setUploads(&up);
                QCborArray uploading, waiting;
                Ed3kUploadsBridge::appendRows(uploading, waiting);
                for (const auto& u : uploading) {
                    const QCborMap bar = u.toMap().value(QStringLiteral("upStatus")).toMap();
                    const QCborArray sent = bar.value(QStringLiteral("sent")).toArray();
                    sawSentBar = sawSentBar || (!sent.isEmpty() && !bar.value(QStringLiteral("next")).toArray().isEmpty()
                                                && sent.at(0).toArray().at(1).toInteger() >= sent.at(0).toArray().at(0).toInteger());
                }
            }
        }
        for (const auto& r : w)
            sawNick = sawNick || r.nick == QStringLiteral("bob");
        for (const auto& r : w)
            if (r.place >= 1 && r.address == QStringLiteral("127.0.0.1") && r.port != 0 && !rankedWithAddress) {
                rankedWithAddress = true;
                Ed3kUploadsBridge::setUploads(&up);
                QCborArray uploading, waiting;
                Ed3kUploadsBridge::appendRows(uploading, waiting);
                if (!waiting.isEmpty())
                    waitingRow = waiting.at(0).toMap();
            }
    });

    Fetcher fb(b, db.path()), fc(c, dc.path()), fd(d, dd.path());
    for (Fetcher* f : {&fb, &fc, &fd}) {
        f->setSearchEnabled(false);
        f->start();
    }
    // b's download source a, as Transfers lists it: its stream, endpoint and Hello
    bool sawSource = false;
    bool sawHello = false;
    bool sawDownloading = false;   // the Downloading list: a holding, our pieces counted
    bool sawComplete = false;      // a's FileStatus.have: every piece (was: empty bitmap read as not told)
    const std::size_t pieces = (std::size_t(data.size()) + 4 * 1024 * 1024 - 1) / (4 * 1024 * 1024);
    bool sawKnownSource = false;   // Known Clients: the node b downloads from, once
    Ed3kUploads upB(b);
    QTimer sourcePoll;
    connect(&sourcePoll, &QTimer::timeout, this, [&] {
        Ed3kUploadsBridge::setUploads(&upB);
        QCborArray known;
        Ed3kUploadsBridge::appendKnown(known);
        Ed3kUploadsBridge::setUploads(&up);
        if (known.size() == 1 && known.at(0).toMap().value(QStringLiteral("downloadState")).toString() == QStringLiteral("Downloading"))
            sawKnownSource = true;
        for (const auto& s : Ed3kJoinBase::sourcesAt(b, root))
            if (s.node == sourceOf(a).id && s.endpoint && s.size == std::uint64_t(data.size())
                && Ed3kJoinBase::sourceAt(b, ::ed3k::KeyKind::Node, s.node))
                sawSource = true;
        if (auto* e = b.engine())
            if (const auto h = e->peerHello(sourceOf(a).id); h && h->agent.starts_with("eMuleQt") && h->remote)
                sawHello = true;
        for (const auto& s : Ed3kJoinBase::downloadingAt(b))
            if (s.node == sourceOf(a).id && s.holding && s.ownPieces.size() == pieces) {
                sawDownloading = true;
                bool all = s.haveKnown;
                for (std::size_t p = 0; all && p < pieces; ++p)
                    all = p / 8 >= s.have.size() || ((s.have[p / 8] >> (p % 8)) & 1u) != 0;
                sawComplete = sawComplete || all;
            }
    });
    sourcePoll.start(1);
    QVERIFY(fb.fetch(root, std::uint64_t(data.size()), sourceOf(a)));
    QVERIFY(fc.fetch(root, std::uint64_t(data.size()), sourceOf(a)));
    QVERIFY(fd.fetch(root, std::uint64_t(data.size()), sourceOf(a)));
    // the joins still answer the blocks: the view only observes
    QTRY_VERIFY_WITH_TIMEOUT(fb.got == data && fc.got == data && fd.got == data, 60000);
    sourcePoll.stop();
    QVERIFY(sawSource);
    QVERIFY(sawHello);
    QVERIFY(sawDownloading);
    QVERIFY(sawKnownSource);
    QVERIFY(sawComplete);
    QVERIFY(mostHolding >= 1);
    QVERIFY(mostHolding <= 2);   // the two slots
    QVERIFY(sawWaiting);         // three nodes, two slots: one waited
    QVERIFY(named);
    QVERIFY(holderWithAddress);
    QVERIFY(peerAtMatched);
    QVERIFY(sawSentBar);
    QVERIFY(rankedWithAddress);
    QCOMPARE(waitingRow.value(QStringLiteral("addr")).toString(), QStringLiteral("127.0.0.1"));
    QVERIFY(waitingRow.value(QStringLiteral("port")).toInteger() > 0);
    QVERIFY(waitingRow.value(QStringLiteral("queueRank")).toInteger() >= 1);
    // its Hello: "eMuleQt 0.x" as eD2K writes software, no ED2K bit on a plain node
    QVERIFY2(waitingRow.value(QStringLiteral("software")).toString().startsWith(QStringLiteral("eMuleQt v")),
             qPrintable(waitingRow.value(QStringLiteral("software")).toString()));
    QVERIFY(waitingRow.value(QStringLiteral("helloKnown")).toBool());
    QVERIFY(sawNick);
    // per peer this run: b got the whole file from a
    QCOMPARE(b.peerBytes(::ed3k::KeyKind::Node, sourceOf(a).id).down, std::uint64_t(data.size()));
    // done: the downloaders close their streams, the slots end
    fb.stop();
    fc.stop();
    fd.stop();
    // an idle slot ends after about a minute (SlotEnd::Idle) when the close is not seen
    QTRY_COMPARE_WITH_TIMEOUT(up.uploading().size(), std::size_t(0), 150000);
    // ended turns count as sent to that peer
    QVERIFY(up.peerBytes(::ed3k::KeyKind::Node, sourceOf(b).id).first >= std::uint64_t(data.size()));
    shared.stop();
}

void tst_Ed3kUploads::anonymousRowsAreKeptApart()
{
    namespace e = ::ed3k::event;
    using ::ed3k::KeyKind;
    Ed3kSession s;   // not started: the events by hand
    Ed3kUploads up(s);
    ::ed3k::Root root;
    root.bytes.fill(9);
    const auto sendNode = [&s](const ::ed3k::Event& ev) {
        bool handled = false;
        emit s.eventPolled(ev, &handled);
        emit s.keyedEventPolled(ev, KeyKind::Node, &handled);   // the session emits both for the node key
        return handled;
    };
    const auto sendAnon = [&s](const ::ed3k::Event& ev) {
        bool handled = false;
        emit s.keyedEventPolled(ev, KeyKind::Anon, &handled);
        return handled;
    };
    // the same downloader ID at both nodes: two rows, each of its key; node-key events once
    QVERIFY(!sendNode(e::FileRequested{node(5), root, std::nullopt, true, false, false}));
    QVERIFY(!sendAnon(e::FileRequested{node(5), root, std::nullopt, true, false, false}));
    QCOMPARE(up.size(), std::size_t(2));
    const auto w = up.waiting();
    QCOMPARE(w.size(), std::size_t(2));
    QCOMPARE(std::ranges::count(w, KeyKind::Anon, &Ed3kUploads::Row::key), 1);
    // §14.2 hint: node key only
    std::array<std::uint8_t, 12> prefix{};
    prefix.fill(5);
    QVERIFY(up.hasNodeStarting(prefix));
    // the anonymous slot is the anonymous row's
    QVERIFY(!sendAnon(e::SlotUsed{node(5), 1000, false}));
    QCOMPARE(up.uploading().size(), std::size_t(1));
    QCOMPARE(up.uploading().front().key, KeyKind::Anon);
    QCOMPARE(up.waiting().size(), std::size_t(1));
    QCOMPARE(up.waiting().front().key, KeyKind::Node);

    // GetUploads: the key, no address for the anonymous one
    Ed3kUploadsBridge::setUploads(&up);
    QCborArray uploading, waiting;
    Ed3kUploadsBridge::appendRows(uploading, waiting);
    QCOMPARE(uploading.size(), 1);
    QCOMPARE(waiting.size(), 1);
    QCOMPARE(uploading.at(0).toMap().value(QStringLiteral("key")).toString(), QStringLiteral("Anonymous"));
    QVERIFY(uploading.at(0).toMap().value(QStringLiteral("addr")).toString().isEmpty());
    QCOMPARE(waiting.at(0).toMap().value(QStringLiteral("key")).toString(), QStringLiteral("Node"));
    // details per key: the anonymous one holds the slot, the node one waits
    const QString hex = QStringLiteral("05").repeated(16);
    const auto anonDetails = Ed3kUploadsBridge::details(QStringLiteral("ed3k:anon:") + hex);
    QVERIFY(anonDetails);
    QVERIFY(anonDetails->value(QStringLiteral("anonymous")).toBool());
    QCOMPARE(anonDetails->value(QStringLiteral("uploadState")).toString(), QStringLiteral("Transferring"));
    const auto nodeDetails = Ed3kUploadsBridge::details(QStringLiteral("ed3k:") + hex);
    QVERIFY(nodeDetails);
    QCOMPARE(nodeDetails->value(QStringLiteral("uploadState")).toString(), QStringLiteral("OnQueue"));

    // hiding stops: the anonymous node's rows go
    QSignalSpy changed(&up, &Ed3kUploads::changed);
    emit s.hide().stopped();
    QCOMPARE(changed.count(), 1);
    QCOMPARE(up.size(), std::size_t(1));
    QVERIFY(up.uploading().empty());
}

void tst_Ed3kUploads::statsSumBothNodesWhileHiding()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    s.setUploadSlots(3);
    const auto plain = s.uploadQueueStats();
    QVERIFY(plain);
    QCOMPARE(plain->slotCount, 3u);
    Ed3kHideSettings h;
    h.on = true;
    s.setHideSettings(h);
    QVERIFY(s.hide().hiding());
    auto* eng = s.engine();
    QVERIFY(eng);
    // the anonymous node's policy runs with the full limit (Ed3kHide::started)
    const auto anon = eng->queueStats(::ed3k::KeyKind::Anon);
    QVERIFY(anon);
    QCOMPARE(anon->slotCount, 3u);
    const auto nodeStats = eng->queueStats();
    QVERIFY(nodeStats);
    const auto both = s.uploadQueueStats();
    QVERIFY(both);
    QCOMPARE(both->holders, nodeStats->holders + anon->holders);
    QCOMPARE(both->waiting, nodeStats->waiting + anon->waiting);
    QCOMPARE(both->slotCount, std::max(nodeStats->slotCount, anon->slotCount));   // one upload limit
    // the view lists both queues (empty here) without failing
    Ed3kUploads up(s);
    QVERIFY(up.uploading().empty() && up.waiting().empty());
    s.stop();
}

QTEST_GUILESS_MAIN(tst_Ed3kUploads)
#include "tst_Ed3kUploads.moc"
