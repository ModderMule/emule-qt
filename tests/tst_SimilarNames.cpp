/// @file tst_SimilarNames.cpp
/// @brief Similar Files tab scoring: normalization, trigram Dice score, ranking.

#include "TestHelpers.h"

#include "files/SimilarNames.h"

#include <QElapsedTimer>
#include <QTest>

using namespace eMule;
using namespace Qt::StringLiterals;

class tst_SimilarNames : public QObject {
    Q_OBJECT

private slots:
    void normalize_dropsExtensionAndPunctuation();
    void score_identicalIs100();
    void score_ignoresCaseSeparatorsExtension();
    void score_releaseVariantsScoreHigh();
    void score_unrelatedScoresLow();
    void rank_bestFirstAndCapped();
    void rank_emptyQuery();
    void rank_largeListIsFast();
};

void tst_SimilarNames::normalize_dropsExtensionAndPunctuation()
{
    QCOMPARE(SimilarNames::normalize(u"The.Movie_2019-[1080p].MKV"_s), u"the movie 2019 1080p"_s);
    QCOMPARE(SimilarNames::normalize(u"no extension here"_s), u"no extension here"_s);
    // not an extension: too long
    QCOMPARE(SimilarNames::normalize(u"file.longextension"_s), u"file longextension"_s);
}

void tst_SimilarNames::score_identicalIs100()
{
    QCOMPARE(SimilarNames::score(u"Some Album - Track 01.mp3"_s, u"Some Album - Track 01.mp3"_s), 100);
}

void tst_SimilarNames::score_ignoresCaseSeparatorsExtension()
{
    QCOMPARE(SimilarNames::score(u"Some.Album.Track.01.mp3"_s, u"some album track 01.flac"_s), 100);
}

void tst_SimilarNames::score_releaseVariantsScoreHigh()
{
    const int s = SimilarNames::score(u"Big.Buck.Bunny.2008.1080p.BluRay.x264.mkv"_s,
                                      u"Big Buck Bunny (2008) 720p BluRay x264.avi"_s);
    QVERIFY2(s >= 60, qPrintable(QString::number(s)));
}

void tst_SimilarNames::score_unrelatedScoresLow()
{
    const int s = SimilarNames::score(u"Big.Buck.Bunny.2008.1080p.mkv"_s, u"holiday photos march.zip"_s);
    QVERIFY2(s < 30, qPrintable(QString::number(s)));
}

void tst_SimilarNames::rank_bestFirstAndCapped()
{
    const std::vector<QString> names{
        u"unrelated document.pdf"_s,
        u"Big Buck Bunny 720p.avi"_s,
        u"Big.Buck.Bunny.2008.1080p.mkv"_s,
        u"Big Buck Bunny 2008 1080p sample.mkv"_s,
    };
    const auto hits = SimilarNames::rank(u"Big.Buck.Bunny.2008.1080p.mkv"_s, names, 50, 2);
    QCOMPARE(hits.size(), std::size_t(2));
    QCOMPARE(hits[0].index, std::size_t(2));
    QCOMPARE(hits[0].score, 100);
    QCOMPARE(hits[1].index, std::size_t(3));
    QVERIFY(hits[1].score < 100);
}

void tst_SimilarNames::rank_emptyQuery()
{
    const std::vector<QString> names{u"a.mkv"_s};
    QVERIFY(SimilarNames::rank(u""_s, names, 50, 10).empty());
}

void tst_SimilarNames::rank_largeListIsFast()
{
    // 200k names ~ 60 chars: the on-demand scan the tab waits for
    std::vector<QString> names;
    names.reserve(200'000);
    for (int i = 0; i < 200'000; ++i)
        names.push_back(u"Some.Release.Name.%1.S01E%2.1080p.WEB-DL.x264-GROUP%3.mkv"_s.arg(i).arg(i % 24).arg(i % 97));
    QElapsedTimer t;
    t.start();
    const auto hits = SimilarNames::rank(u"Some Release Name 42 S01E18 1080p WEB-DL.mkv"_s, names, 50, 100);
    const qint64 ms = t.elapsed();
    qInfo("rank over 200k names: %lld ms, %zu hits", ms, hits.size());
    QCOMPARE(hits.size(), std::size_t(100));
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    constexpr qint64 budgetMs = 20000; // MSVC debug iterators: ~7s here
#else
    constexpr qint64 budgetMs = 5000;
#endif
    QVERIFY2(ms < budgetMs, qPrintable(QString::number(ms)));
}

QTEST_GUILESS_MAIN(tst_SimilarNames)
#include "tst_SimilarNames.moc"
