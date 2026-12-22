/// @file tst_AppIcon.cpp
/// @brief App/tray donkey: Santa hat season and the resources of every variant.

#include "app/AppIcon.h"
#include "app/SkinIcons.h"
#include "prefs/Preferences.h"

#include <QFile>
#include <QTest>

using namespace eMule;

class tst_AppIcon : public QObject {
    Q_OBJECT

private slots:
    void cleanup() { SkinIcons::instance().setFiles({}); }

    void season_data()
    {
        QTest::addColumn<QDate>("date");
        QTest::addColumn<bool>("on");
        QTest::newRow("dec 19") << QDate(2026, 12, 19) << false;
        QTest::newRow("dec 20") << QDate(2026, 12, 20) << true;
        QTest::newRow("dec 31") << QDate(2026, 12, 31) << true;
        QTest::newRow("new year") << QDate(2027, 1, 1) << false;
        QTest::newRow("leap dec 18") << QDate(2028, 12, 18) << false;
        QTest::newRow("leap dec 19") << QDate(2028, 12, 19) << true;
        QTest::newRow("leap dec 31") << QDate(2028, 12, 31) << true;
    }
    void season()
    {
        QFETCH(QDate, date);
        QFETCH(bool, on);
        QCOMPARE(isXmasSeason(date), on);
    }

    void switchOffKeepsTheHatAway()
    {
        thePrefs.setXmasIcons(false);
        QVERIFY(!xmasHatOn());
        thePrefs.setXmasIcons(true);
        QCOMPARE(xmasHatOn(), isXmasSeason(QDate::currentDate()));
    }

    // A missing resource is a silent blank icon
    void everyVariantExists()
    {
        for (const bool lowId : {false, true}) {
            for (const bool xmas : {false, true}) {
                QCOMPARE(appIcon(lowId, xmas).availableSizes().size(), 6);
                for (const bool connected : {false, true}) {
                    const QString path = trayIconPath(connected, lowId, xmas);
                    QVERIFY2(QFile::exists(path), qPrintable(path));
                    QCOMPARE(path.contains(QStringLiteral("Xmas")), xmas);
                }
            }
            QVERIFY(appIcon(lowId, true).pixmap(128, 128).toImage()
                    != appIcon(lowId, false).pixmap(128, 128).toImage());
        }
    }

    void skinnedTrayIconWinsOverTheHat()
    {
        SkinIcons::instance().setFiles({{QStringLiteral("trayconnected"), QStringLiteral("/skin/a.ico")}});
        QCOMPARE(trayIconPath(true, false, true), QStringLiteral(":/icons/TrayConnected.ico"));
        QCOMPARE(trayIconPath(true, true, true), QStringLiteral(":/icons/TrayLowIDXmas.ico"));
    }
};

QTEST_MAIN(tst_AppIcon)
#include "tst_AppIcon.moc"
