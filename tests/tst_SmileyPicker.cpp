/// @file tst_SmileyPicker.cpp
/// @brief Smiley pop-up: what it offers, what a pick types, the recently used row.

#include "app/UiState.h"
#include "controls/SmileyPicker.h"
#include "utils/Smileys.h"

#include <QApplication>
#include <QFontMetrics>
#include <QImage>
#include <QLineEdit>
#include <QScopeGuard>
#include <QSet>
#include <QStyle>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>

using namespace eMule;
using namespace Qt::StringLiterals;

namespace {

QStringList offered(const SmileyPicker& picker)
{
    QStringList codes;
    for (const auto* btn : picker.findChildren<QToolButton*>())
        codes << btn->accessibleName();
    return codes;
}

void click(SmileyPicker& picker, const QString& code)
{
    for (auto* btn : picker.findChildren<QToolButton*>()) {
        if (btn->accessibleName() == code) {
            btn->click();
            return;
        }
    }
    QFAIL(qPrintable(u"not offered: "_s + code));
}

} // namespace

class tst_SmileyPicker : public QObject {
    Q_OBJECT

private slots:
    void init();
    void offersEachOnce();
    void withoutUnicodeOnlyClassics();
    void pickTypesAndIsRemembered();
    void unknownRecentsAreSkipped();
    void recentsAreCappedAndSurviveARestart();
    void spacing_data();
    void spacing();
    void undoAndSelection();
    void wideEmojiAreNotElided();
    void screenshot();

private:
    QTemporaryDir m_cfg;
};

void tst_SmileyPicker::init()
{
    QVERIFY(m_cfg.isValid());
    theUiState.load(m_cfg.path());   // never the real uistate.yml
}

void tst_SmileyPicker::offersEachOnce()
{
    QLineEdit input;
    const SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
    const QStringList codes = offered(picker);
    QVERIFY2(codes.size() > 200, qPrintable(QString::number(codes.size())));
    QCOMPARE(QSet<QString>(codes.begin(), codes.end()).size(), codes.size());
    QVERIFY(codes.contains(u"👍"_s));
}

void tst_SmileyPicker::withoutUnicodeOnlyClassics()
{
    theUiState.addRecentSmiley(u"👍"_s);
    QLineEdit input;
    const SmileyPicker picker(&input, SmileyPicker::Emoji::Hide);
    QCOMPARE(offered(picker).size(), qsizetype(Smileys::picker().size()));
}

void tst_SmileyPicker::pickTypesAndIsRemembered()
{
    QLineEdit input(u"hi"_s);
    {
        SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
        click(picker, u"🍺"_s);
    }
    {
        SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
        click(picker, u":-)"_s);
    }
    QCOMPARE(input.text(), u"hi🍺 :-)"_s);
    QCOMPARE(theUiState.recentSmileys().first(2), (QStringList{u":-)"_s, u"🍺"_s}));

    const SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
    QCOMPARE(offered(picker).first(2), (QStringList{u":-)"_s, u"🍺"_s}));
}

void tst_SmileyPicker::unknownRecentsAreSkipped()
{
    theUiState.addRecentSmiley(u"&junk"_s);
    QLineEdit input;
    const SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
    QVERIFY(!offered(picker).contains(u"&junk"_s));
}

void tst_SmileyPicker::recentsAreCappedAndSurviveARestart()
{
    QTemporaryDir cfg;
    UiState s;
    s.load(cfg.path());
    for (int i = 0; i < 40; ++i)
        s.addRecentSmiley(QString::number(i));
    const QStringList picks{u":-|"_s, u":'("_s, u">_>"_s, u"❤️"_s, u"👍"_s};
    for (const QString& code : picks)
        s.addRecentSmiley(code);
    s.addRecentSmiley(u":-|"_s);   // again: moves to the front
    s.save();
    QCOMPARE(s.recentSmileys().size(), 18);

    UiState back;
    back.load(cfg.path());
    QCOMPARE(back.recentSmileys(), s.recentSmileys());
    QCOMPARE(back.recentSmileys().first(5),
             (QStringList{u":-|"_s, u"👍"_s, u"❤️"_s, u">_>"_s, u":'("_s}));
}

void tst_SmileyPicker::spacing_data()
{
    QTest::addColumn<QString>("text");
    QTest::addColumn<int>("cursor");
    QTest::addColumn<QString>("code");
    QTest::addColumn<QString>("result");
    QTest::newRow("classic in a word") << u"ab"_s << 1 << u":-)"_s << u"a :-) b"_s;
    QTest::newRow("classic after space") << u"a "_s << 2 << u":-)"_s << u"a :-)"_s;
    QTest::newRow("emoji in a word") << u"ab"_s << 1 << u"👍"_s << u"a👍b"_s;
    QTest::newRow("emoji after emoji") << u"👍"_s << 2 << u"👍"_s << u"👍👍"_s;
    QTest::newRow("emoji after classic") << u":-)"_s << 3 << u"👍"_s << u":-) 👍"_s;
    QTest::newRow("emoji before classic") << u":-)"_s << 0 << u"👍"_s << u"👍 :-)"_s;
}

void tst_SmileyPicker::spacing()
{
    QFETCH(QString, text);
    QFETCH(int, cursor);
    QFETCH(QString, code);
    QFETCH(QString, result);
    QLineEdit input(text);
    input.setCursorPosition(cursor);
    SmileyPicker::insertInto(&input, code);
    QCOMPARE(input.text(), result);
}

void tst_SmileyPicker::undoAndSelection()
{
    QLineEdit input;
    input.insert(u"hello you"_s);
    input.setSelection(6, 3);
    SmileyPicker::insertInto(&input, u"👋"_s);
    QCOMPARE(input.text(), u"hello 👋"_s);
    input.undo();
    QCOMPARE(input.text(), u"hello you"_s);
}

/// Windows: Segoe UI Emoji is wider than the button, the style drew "..." for most of them.
void tst_SmileyPicker::wideEmojiAreNotElided()
{
    // the macOS style never elides; Fusion does it as the Windows styles do
    const QString oldStyle = QApplication::style()->name();
    const auto restore = qScopeGuard([&] { QApplication::setStyle(oldStyle); });
    QApplication::setStyle(u"Fusion"_s);

    QLineEdit input;
    SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
    const auto shot = [&](const QString& code) {
        for (auto* btn : picker.findChildren<QToolButton*>()) {
            if (btn->accessibleName() == code) {
                btn->setFixedSize(20, 20);   // too narrow with any emoji font
                return btn->grab().toImage();
            }
        }
        return QImage();
    };
    const QFontMetrics fm(picker.font());
    if (!fm.inFontUcs4(U'👍') || !fm.inFontUcs4(U'🍺'))
        QSKIP("no emoji font");
    const QImage thumb = shot(u"👍"_s);
    QVERIFY(!thumb.isNull());
    QVERIFY(thumb != shot(u"🍺"_s));   // elided: both the same dots
}

/// EMULE_SHOT=<file.png> saves the pop-up for a look.
void tst_SmileyPicker::screenshot()
{
    const QString file = qEnvironmentVariable("EMULE_SHOT");
    if (file.isEmpty())
        QSKIP("EMULE_SHOT not set");
    for (const auto& code : {u"👍"_s, u":-D"_s, u"❤️"_s})
        theUiState.addRecentSmiley(code);
    QLineEdit input;
    SmileyPicker picker(&input, SmileyPicker::Emoji::Offer);
    picker.resize(picker.sizeHint());
    QVERIFY(picker.grab().save(file));
}

QTEST_MAIN(tst_SmileyPicker)
#include "tst_SmileyPicker.moc"
