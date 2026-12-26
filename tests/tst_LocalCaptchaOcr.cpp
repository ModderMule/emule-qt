// Local captcha OCR (EMULE_LOCAL_OCR) on MFC-style captchas: srchybrid/CaptchaGenerator.cpp
// rebuilt with Qt (Arial Bold, same random ranges, CxImage rotate + 2-colour palette).
// Benchmark behind the choice: docs/local-captcha-ocr.local.md

#include "utils/LocalCaptchaOcr.h"

#include <QBuffer>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QImage>
#include <QPainter>
#include <QRandomGenerator>
#include <QTest>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace eMule;

namespace {

constexpr char kMfcLetters[] = "ABCDEFGHIJKLMNPQRSTUVWXYZ123456789";   // schCaptchaContent
constexpr int kLetterSize = 32;   // LETTERSIZE
constexpr int kCrowded = 18;      // CROWDEDSIZE

QString arialBold()
{
    static const QString family = [] {
        for (const char* path : {"/System/Library/Fonts/Supplemental/Arial Bold.ttf", "C:/Windows/Fonts/arialbd.ttf",
                                 "/usr/share/fonts/truetype/msttcorefonts/Arial_Bold.ttf"}) {
            if (!QFile::exists(QString::fromLatin1(path)))
                continue;
            const int id = QFontDatabase::addApplicationFont(QString::fromLatin1(path));
            if (const QStringList f = QFontDatabase::applicationFontFamilies(id); !f.isEmpty())
                return f.first();
        }
        return QString();
    }();
    return family;
}

/// One letter: DrawString(x=off, y=32, "Arial", lSize, 1000) then Rotate2(bilinear, keep size).
QImage mfcLetter(QChar ch, int lSize, int xOff, double angleDeg)
{
    // GDI lfHeight > 0 is the cell height: winAscent + winDescent = 2288 units
    QFont font(arialBold());
    font.setBold(true);
    font.setPixelSize(qRound(lSize * 2048.0 / 2288.0));
    QImage text(kLetterSize, kLetterSize, QImage::Format_Grayscale8);
    text.fill(0);
    {
        QPainter p(&text);
        p.setFont(font);
        p.setPen(Qt::white);
        // the text rect's bottom lands one row below the 32 px letter
        p.drawText(QPointF(xOff, 33 - lSize + lSize * 1854.0 / 2288.0), QString(ch));
    }
    // any lit pixel (anti-aliased edge too) becomes black
    auto lit = [&](int x, int y) {
        return (x < 0 || y < 0 || x >= kLetterSize || y >= kLetterSize) ? 0.0 : (qGray(text.pixel(x, y)) > 0 ? 1.0 : 0.0);
    };
    const double a = -angleDeg * M_PI / 180.0;
    const double c = std::cos(a), s = std::sin(a), mid = kLetterSize / 2.0;
    QImage out(kLetterSize, kLetterSize, QImage::Format_Grayscale8);
    for (int y = 0; y < kLetterSize; ++y) {
        for (int x = 0; x < kLetterSize; ++x) {
            const double dx = x - mid, dy = y - mid;
            const double ox = c * dx + s * dy + mid - 0.5, oy = c * dy - s * dx + mid - 0.5;
            const int x0 = int(std::floor(ox)), y0 = int(std::floor(oy));
            const double fx = ox - x0, fy = oy - y0;
            const double v = lit(x0, y0) * (1 - fx) * (1 - fy) + lit(x0 + 1, y0) * fx * (1 - fy)
                           + lit(x0, y0 + 1) * (1 - fx) * fy + lit(x0 + 1, y0 + 1) * fx * fy;
            // paletted target: the nearer of the two colours
            out.setPixel(x, y, v >= 0.5 ? qRgb(0, 0, 0) : qRgb(255, 255, 255));
        }
    }
    return out;
}

/// CCaptchaGenerator::ReGenerateCaptcha(4); Jitter(1) moves no pixel ((long) of |r| < 1 is 0).
QImage mfcCaptcha(QRandomGenerator& rng, QString& text)
{
    constexpr int kLetters = 4;
    QImage img(kLetterSize + (kLetters - 1) * kCrowded, 32, QImage::Format_Grayscale8);
    img.fill(255);
    for (int i = 0; i < kLetters; ++i) {
        const QChar ch = QLatin1Char(kMfcLetters[rng.bounded(65536) % 34]);
        text += ch;
        const int size = rng.bounded(65536) % 10;
        const int off = 3 + rng.bounded(65536) % 11;
        const double rotate = 35 - (rng.bounded(65536) % 70);
        const QImage letter = mfcLetter(ch, 40 - size, off, rotate);
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < kLetterSize; ++x)
                if (qGray(img.pixel(i * kCrowded + x, y)) != 0)   // black stays
                    img.setPixel(i * kCrowded + x, y, letter.pixel(x, y));
    }
    return img.convertToFormat(QImage::Format_Mono, Qt::ThresholdDither);
}

QByteArray bmp(const QImage& img)
{
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    img.save(&buffer, "BMP");
    return out;
}

} // namespace

class tst_LocalCaptchaOcr : public QObject {
    Q_OBJECT

private slots:
    void modelLoads();
    void badInput_isRefused();
    void lengthIsKept();
    void mfcCaptchas_mostlySolved();
    void benchmarkSet();
};

void tst_LocalCaptchaOcr::modelLoads()
{
    QVERIFY(LocalCaptchaOcr::available());
}

void tst_LocalCaptchaOcr::badInput_isRefused()
{
    QString error;
    QVERIFY(LocalCaptchaOcr::solve(QByteArray("dummy:ABCD"), &error).isEmpty());
    QCOMPARE(error, QStringLiteral("bad"));
    QVERIFY(LocalCaptchaOcr::solve(QImage(4, 4, QImage::Format_Mono), &error).isEmpty());
    QCOMPARE(error, QStringLiteral("bad"));
    QImage white(86, 32, QImage::Format_Mono);
    white.fill(1);
    QVERIFY(LocalCaptchaOcr::solve(white, &error, 17).isEmpty());
    QCOMPARE(error, QStringLiteral("bad"));
}

void tst_LocalCaptchaOcr::lengthIsKept()
{
    if (arialBold().isEmpty())
        QSKIP("no Arial Bold");
    QRandomGenerator rng(7);
    QString truth;
    const QImage img = mfcCaptcha(rng, truth);
    QString error;
    // chat size: 4 letters without asking
    QCOMPARE(LocalCaptchaOcr::solve(bmp(img), &error).size(), 4);
    for (const int n : {3, 5, 6}) {
        const QString text = LocalCaptchaOcr::solve(img, &error, n);
        QCOMPARE(text.size(), n);
        QVERIFY(std::ranges::all_of(text, [](QChar c) { return std::strchr(LocalCaptchaOcr::kAlphabet, c.toLatin1()); }));
    }
}

void tst_LocalCaptchaOcr::mfcCaptchas_mostlySolved()
{
    if (arialBold().isEmpty())
        QSKIP("no Arial Bold");
    constexpr int kCount = 60;
    QRandomGenerator rng(4026);
    int solved = 0;
    QStringList misses;
    for (int i = 0; i < kCount; ++i) {
        QString truth;
        const QImage img = mfcCaptcha(rng, truth);
        QString error;
        // as the wire has it: a 1-bit BMP
        const QString got = LocalCaptchaOcr::solve(bmp(img), &error);
        if (got == truth)
            ++solved;
        else
            misses << truth + u'>' + (got.isEmpty() ? error : got);
    }
    qInfo().noquote() << QStringLiteral("MFC captchas: %1/%2 solved; missed %3").arg(solved).arg(kCount).arg(misses.join(u' '));
    // benchmark: CNN 9x %, ddddocr 65 % of 300; floors well under them
    const int floor = LocalCaptchaOcr::chatModel() ? 85 : 45;
    QVERIFY2(solved * 100 >= kCount * floor, qPrintable(QString::number(solved)));
}

/// EMULE_OCR_EVAL_DIR=<sets dir>: scores the C++ path on the benchmark's sets
/// (<dir>/{mfc,emuleqt}/labels.tsv + NNNN.bmp, tools/captcha-ocr-bench.local.d)
void tst_LocalCaptchaOcr::benchmarkSet()
{
    const QString dir = qEnvironmentVariable("EMULE_OCR_EVAL_DIR");
    if (dir.isEmpty())
        QSKIP("EMULE_OCR_EVAL_DIR not set");
    for (const QString& set : {QStringLiteral("mfc"), QStringLiteral("emuleqt")}) {
        QFile labels(dir + u'/' + set + QStringLiteral("/labels.tsv"));
        QVERIFY(labels.open(QIODevice::ReadOnly));
        int n = 0, solved = 0;
        while (!labels.atEnd()) {
            const QStringList f = QString::fromLatin1(labels.readLine()).trimmed().split(u'\t');
            if (f.size() != 2)
                continue;
            QFile img(dir + u'/' + set + u'/' + f[0] + QStringLiteral(".bmp"));
            QVERIFY(img.open(QIODevice::ReadOnly));
            ++n;
            if (LocalCaptchaOcr::solve(img.readAll()) == f[1])
                ++solved;
        }
        qInfo().noquote() << QStringLiteral("%1: %2/%3 = %4 %").arg(set).arg(solved).arg(n).arg(100.0 * solved / qMax(1, n), 0, 'f', 1);
    }
}

QTEST_MAIN(tst_LocalCaptchaOcr)
#include "tst_LocalCaptchaOcr.moc"
