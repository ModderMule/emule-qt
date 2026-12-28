/// @file tst_PreviewGapFiller.cpp
/// @brief media/PreviewGapFiller — a player gets through the holes of an unfinished file.

#include "media/PreviewGapFiller.h"

#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>

using namespace eMule;

namespace {

QByteArray be(quint64 v, int bytes)
{
    QByteArray out(bytes, '\0');
    for (int i = bytes - 1; i >= 0; --i, v >>= 8)
        out[i] = static_cast<char>(v & 0xFF);
    return out;
}

/// Element with an 8 byte size, so its length does not depend on the content
QByteArray el(quint32 id, const QByteArray& data)
{
    const int idLen = id > 0xFFFFFF ? 4 : id > 0xFFFF ? 3 : id > 0xFF ? 2 : 1;
    return be(id, idLen) + be(quint64(data.size()) | (quint64(1) << 56), 8) + data;
}

struct Movie {
    QByteArray data;
    QList<qint64> clusters;
    qint64 cues = 0;
};

/// 8 clusters of 5 blocks of 10000 bytes; @p withCues: seek head and cues
Movie movie(bool withCues)
{
    QByteArray block = QByteArray::fromHex("81000080") + QByteArray(9996, 'x');
    QByteArray body;
    for (int c = 0; c < 8; ++c) {
        QByteArray in = el(0xE7, be(quint64(c) * 1000, 2));
        for (int b = 0; b < 5; ++b)
            in += el(0xA3, block);
        body += el(0x1F43B675, in);
    }
    const qint64 clusterSize = body.size() / 8;
    const auto seekHead = [](qint64 pos) {
        return el(0x114D9B74, el(0x4DBB, el(0x53AB, be(0x1C53BB6B, 4)) + el(0x53AC, be(quint64(pos), 8))));
    };
    const qint64 first = withCues ? seekHead(0).size() : 0;
    QByteArray cues;
    for (int c = 0; c < 8; ++c)
        cues += el(0xBB, el(0xB3, be(quint64(c) * 1000, 2))
                             + el(0xB7, el(0xF7, be(1, 1)) + el(0xF1, be(quint64(first + c * clusterSize), 8))));
    const QByteArray segment = withCues ? seekHead(first + body.size()) + body + el(0x1C53BB6B, cues) : body;
    Movie m;
    m.data = el(0x1A45DFA3, el(0x4282, "matroska")) + el(0x18538067, segment);
    const qint64 base = m.data.size() - segment.size();
    for (int c = 0; c < 8; ++c)
        m.clusters << base + first + c * clusterSize;
    m.cues = base + first + body.size();
    return m;
}

/// Reads element by element from a cluster on, as VLC does; every element has to start
/// where the one before ends. Positions of the blocks met; {-1}: lost
QList<qint64> blocksFrom(PreviewGapFiller& f, qint64 at, qint64 end)
{
    QList<qint64> blocks;
    const auto header = [&](quint32& id, qint64& data, qint64& stop) {
        const QByteArray h = f.read(at, 12);
        const quint8 b = h.isEmpty() ? 0 : quint8(h[0]);
        const int idLen = b >= 0x80 ? 1 : b >= 0x40 ? 2 : b >= 0x20 ? 3 : b >= 0x10 ? 4 : 0;
        if (!idLen || h.size() < idLen + 1)
            return false;
        id = 0;
        for (int i = 0; i < idLen; ++i)
            id = (id << 8) | quint8(h[i]);
        const quint8 s = quint8(h[idLen]);
        if (s & 0x80) {
            data = at + idLen + 1;
            stop = data + (s & 0x7F);
        } else if (s == 1) {
            quint64 v = 0;
            for (int i = 1; i < 8; ++i)
                v = (v << 8) | quint8(h[idLen + i]);
            data = at + idLen + 8;
            stop = data + qint64(v);
        } else {
            return false;
        }
        return true;
    };
    while (at < end) {
        quint32 id = 0;
        qint64 data = 0;
        qint64 stop = 0;
        if (!header(id, data, stop) || stop > end)
            return {-1};
        if (id == 0x1F43B675) {
            at = data;
            continue;
        }
        if (id == 0xA3 && stop - data > 8)   // not the empty key frame in a hole
            blocks << at;
        else if (id != 0xA3 && id != 0xE7 && id != 0xEC && id != 0x1C53BB6B)
            return {-1};
        at = stop;
    }
    return blocks;
}

QString write(const QTemporaryDir& dir, QByteArray data, const QList<qint64>& gaps)
{
    for (qsizetype i = 0; i < gaps.size(); i += 2)
        for (qint64 at = gaps[i]; at <= gaps[i + 1]; ++at)
            data[at] = '#';   // never to be seen
    const QString path = dir.filePath(QStringLiteral("a.part"));
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size() ? path : QString();
}

} // namespace

class tst_PreviewGapFiller : public QObject {
    Q_OBJECT

private slots:
    void zerosForOtherFormats();
    void matroskaReadsThroughHoles_data();
    void matroskaReadsThroughHoles();
    void matroskaCuesInAHole();
};

void tst_PreviewGapFiller::zerosForOtherFormats()
{
    QTemporaryDir dir;
    const QByteArray data(100000, 'a');
    const QString path = write(dir, data, {1000, 49999});
    PreviewGapFiller f(path, data.size(), {1000, 49999});
    QByteArray want = data;
    want.replace(1000, 49000, QByteArray(49000, '\0'));
    QCOMPARE(f.read(0, data.size()), want);
    QCOMPARE(f.read(20000, 40000), want.mid(20000, 40000));
    QCOMPARE(f.read(data.size() - 10, 100).size(), 10);
}

void tst_PreviewGapFiller::matroskaReadsThroughHoles_data()
{
    QTest::addColumn<bool>("cues");
    QTest::addColumn<QList<qint64>>("gaps");   // relative to the first cluster
    for (const bool cues : {true, false}) {
        const char* tag = cues ? "cues" : "no cues";
        QTest::addRow("%s, across clusters", tag) << cues << QList<qint64>{75000, 180000};
        QTest::addRow("%s, inside one", tag) << cues << QList<qint64>{62000, 85000};
        QTest::addRow("%s, two holes", tag) << cues << QList<qint64>{75000, 130000, 215000, 260000};
    }
}

void tst_PreviewGapFiller::matroskaReadsThroughHoles()
{
    QFETCH(bool, cues);
    QFETCH(QList<qint64>, gaps);
    const Movie m = movie(cues);
    for (qint64& g : gaps)
        g += m.clusters.first();
    QTemporaryDir dir;
    const QString path = write(dir, m.data, gaps);
    PreviewGapFiller f(path, m.data.size(), gaps);

    const auto blocks = blocksFrom(f, m.clusters.first(), m.data.size());
    QVERIFY(!blocks.contains(-1));
    QVERIFY(blocks.contains(m.clusters.first() + 12 + 11));   // the first
    // whole clusters behind the last hole play in full
    for (const qint64 c : m.clusters)
        if (c > gaps.last())
            QVERIFY(blocks.contains(c + 12 + 11));

    // a seek to any cue, into a hole too, and a read from there sees the same bytes
    const QByteArray all = f.read(0, m.data.size());
    QVERIFY(!all.contains("##"));
    if (cues) {
        for (const qint64 c : m.clusters) {
            PreviewGapFiller fresh(path, m.data.size(), gaps);
            QCOMPARE(fresh.read(c, 4), QByteArray::fromHex("1F43B675"));
            QCOMPARE(fresh.read(c, 30000), all.mid(c, 30000));
            // one step from anywhere in a hole to held bytes, a key frame first
            bool inHole = false;
            for (qsizetype i = 0; i < gaps.size(); i += 2)
                inHole = inHole || (c >= gaps[i] && c <= gaps[i + 1]);
            if (inHole) {
                QCOMPARE(fresh.read(c + 22, 6), QByteArray::fromHex("A38881000080"));
                const auto after = std::ranges::find_if(m.clusters, [&](qint64 n) {
                    for (qsizetype i = 0; i < gaps.size(); i += 2)
                        if (n >= gaps[i] && n <= gaps[i + 1])
                            return false;
                    return n > c;
                });
                qint64 size = 0;
                for (const char b : fresh.read(c + 5, 7))
                    size = (size << 8) | quint8(b);
                QCOMPARE(c + 12 + size, after == m.clusters.end() ? m.data.size() : qMin(*after, m.data.size()));
            }
            QVERIFY(!blocksFrom(fresh, c, m.data.size()).contains(-1));
        }
    }
    // what is held stays as it is
    QCOMPARE(all.first(gaps.first()), m.data.first(gaps.first()));
    QCOMPARE(all.sliced(gaps.last() + 1), m.data.sliced(gaps.last() + 1));
}

void tst_PreviewGapFiller::matroskaCuesInAHole()
{
    const Movie m = movie(true);
    const QList<qint64> gaps{m.clusters[6] + 20000, m.data.size() - 1};
    QTemporaryDir dir;
    PreviewGapFiller f(write(dir, m.data, gaps), m.data.size(), gaps);
    // the player goes there first, by the seek head: an empty element to the end
    QCOMPARE(f.read(m.cues, 2), QByteArray::fromHex("EC01"));
    const auto blocks = blocksFrom(f, m.clusters.first(), m.data.size());
    QVERIFY(!blocks.contains(-1));
    QVERIFY(blocks.contains(m.clusters[6] + 12 + 11));
}

QTEST_GUILESS_MAIN(tst_PreviewGapFiller)
#include "tst_PreviewGapFiller.moc"
