/// @file tst_BtDownloadDir.cpp
/// @brief The BitTorrent default folder follows a preference change at once (#359): without
/// a folder of its own the session saves to the incoming folder and must hear of a new one.

#include "TestHelpers.h"

#include "BtBridge.h"
#include "BtTypes.h"
#include "IpcClientHandler.h"

#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"

#include <QTest>

using namespace eMule;
using namespace eMule::testing;

class tst_BtDownloadDir : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void incomingDirRefreshes();
    void ownFolderHidesIncoming();
    void clearedOwnFolderRefreshes();
    void sameFolderDoesNot();

private:
    [[nodiscard]] static bool btChanged(const QString& key, const QString& value)
    {
        return IpcClientHandler::applyPreferenceChanges({{key, QCborValue(value)}}).btChanged;
    }
    [[nodiscard]] QString dir(const QString& name) const { return m_dir.filePath(name); }

    TempDir m_dir;
};

void tst_BtDownloadDir::initTestCase()
{
    thePrefs.load(dir(QStringLiteral("preferences.yml")));
}

void tst_BtDownloadDir::cleanupTestCase()
{
    BackgroundFileWriter::instance().flush();
}

void tst_BtDownloadDir::init()
{
    thePrefs.setIncomingDir(dir(QStringLiteral("old")));
    thePrefs.setBtDownloadDir({});
}

void tst_BtDownloadDir::incomingDirRefreshes()
{
    const QString to = dir(QStringLiteral("new"));
    QVERIFY(btChanged(QStringLiteral("incomingDir"), to));
    QCOMPARE(BtBridge::settingsFromPrefs().downloadDir, to);
}

void tst_BtDownloadDir::ownFolderHidesIncoming()
{
    const QString own = dir(QStringLiteral("bt"));
    QVERIFY(btChanged(QStringLiteral("btDownloadDir"), own));
    QVERIFY(!btChanged(QStringLiteral("incomingDir"), dir(QStringLiteral("new"))));
    QCOMPARE(BtBridge::settingsFromPrefs().downloadDir, own);
}

void tst_BtDownloadDir::clearedOwnFolderRefreshes()
{
    thePrefs.setBtDownloadDir(dir(QStringLiteral("bt")));
    QVERIFY(btChanged(QStringLiteral("btDownloadDir"), {}));
    QCOMPARE(BtBridge::settingsFromPrefs().downloadDir, dir(QStringLiteral("old")));
}

void tst_BtDownloadDir::sameFolderDoesNot()
{
    QVERIFY(!btChanged(QStringLiteral("incomingDir"), dir(QStringLiteral("old"))));
}

QTEST_GUILESS_MAIN(tst_BtDownloadDir)
#include "tst_BtDownloadDir.moc"
