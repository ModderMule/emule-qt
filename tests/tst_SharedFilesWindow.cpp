/// @file tst_SharedFilesWindow.cpp
/// @brief GetSharedFiles with a query (phone app): filter, order by name, window.

#include "SharedFileRows.h"

#include "TestHelpers.h"
#include "files/KnownFile.h"

#include <QCborArray>
#include <QElapsedTimer>
#include <QTest>

#include <cstring>
#include <memory>

using namespace eMule;

class tst_SharedFilesWindow : public QObject {
    Q_OBJECT

private slots:
    void filtersAndSorts();
    void windowsJoinWithoutGaps();
    void largeShare();

private:
    KnownFile* add(const QString& name, quint32 id)
    {
        auto f = std::make_unique<KnownFile>();
        f->setFileName(name);
        uint8 hash[16]{};
        std::memcpy(hash, &id, sizeof id);
        f->setFileHash(hash);
        m_files.push_back(std::move(f));
        return m_files.back().get();
    }
    static QStringList names(const QCborMap& reply)
    {
        QStringList out;
        for (const QCborValue& v : reply.value(QStringLiteral("files")).toArray())
            out.append(v.toMap().value(QStringLiteral("fileName")).toString());
        return out;
    }

    std::vector<std::unique_ptr<KnownFile>> m_files;
};

void tst_SharedFilesWindow::filtersAndSorts()
{
    m_files.clear();
    const std::vector<KnownFile*> files{add(QStringLiteral("zebra Movie.mkv"), 1), add(QStringLiteral("Another movie.avi"), 2),
                                        add(QStringLiteral("song.mp3"), 3), add(QStringLiteral("movie extras.rar"), 4)};
    SharedFilesQuery q;
    QCOMPARE(names(sharedFilesWindow(files, q, {})),
             (QStringList{QStringLiteral("Another movie.avi"), QStringLiteral("movie extras.rar"), QStringLiteral("song.mp3"),
                          QStringLiteral("zebra Movie.mkv")}));
    q.words = {QStringLiteral("MOVIE")};
    QCOMPARE(sharedFilesWindow(files, q, {}).value(QStringLiteral("matched")).toInteger(), 3);
    q.type = QStringLiteral("Arc");
    QCOMPARE(names(sharedFilesWindow(files, q, {})), QStringList{QStringLiteral("movie extras.rar")});
    q.type = QStringLiteral("Video");
    q.words.append(QStringLiteral("zeb"));
    QCOMPARE(names(sharedFilesWindow(files, q, {})), QStringList{QStringLiteral("zebra Movie.mkv")});
    q.words = {QStringLiteral("nothing")};
    QCOMPARE(names(sharedFilesWindow(files, q, {})), QStringList());
}

void tst_SharedFilesWindow::windowsJoinWithoutGaps()
{
    m_files.clear();
    std::vector<KnownFile*> files;
    for (quint32 i = 0; i < 250; ++i)   // same names too: the hash keeps their order
        files.push_back(add(QStringLiteral("file %1").arg((i * 37) % 50, 3, 10, QChar(u'0')), i + 1));
    QSet<QString> seen;
    SharedFilesQuery q;
    for (q.offset = 0; q.offset < 300; q.offset += 100) {
        const QCborMap r = sharedFilesWindow(files, q, {});
        QCOMPARE(r.value(QStringLiteral("matched")).toInteger(), 250);
        for (const QCborValue& v : r.value(QStringLiteral("files")).toArray())
            seen.insert(v.toMap().value(QStringLiteral("hash")).toString());
    }
    QCOMPARE(seen.size(), 250);
    q.offset = 5000;
    QCOMPARE(names(sharedFilesWindow(files, q, {})), QStringList());
}

void tst_SharedFilesWindow::largeShare()
{
    m_files.clear();
    std::vector<KnownFile*> files;
    for (quint32 i = 0; i < 50'000; ++i)
        files.push_back(add(QStringLiteral("Some long release name %1 1080p.mkv").arg((quint64(i) * 7919) % 50'000), i + 1));
    SharedFilesQuery q;
    q.words = {QStringLiteral("release")};
    QElapsedTimer t;
    t.start();
    const QCborMap r = sharedFilesWindow(files, q, {});
    qInfo("50000 files: %lld ms, %lld bytes", t.elapsed(), qint64(QCborValue(r).toCbor().size()));
    QCOMPARE(names(r).size(), 100);
    QVERIFY(QCborValue(r).toCbor().size() < 32 * 1024);
}

QTEST_GUILESS_MAIN(tst_SharedFilesWindow)
#include "tst_SharedFilesWindow.moc"
