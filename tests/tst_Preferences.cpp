/// @file tst_Preferences.cpp
/// @brief Unit tests for Preferences class (Module 16).

#include "TestHelpers.h"
#include "TestPorts.h"

#include "app/AppConfig.h"
#include "app/CoreSession.h"
#include "crypto/SecretCompare.h"
#include "prefs/PreferenceSchema.h"
#include "prefs/Preferences.h"
#include "net/EMSocket.h"
#include "net/EncryptedStreamSocket.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/OwnerOnly.h"

#include <QCborMap>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTcpServer>
#include <QTest>
#include <QTextStream>
#include <QUdpSocket>

#include <tuple>

using namespace eMule;
using namespace eMule::testing;

class tst_Preferences : public QObject {
    Q_OBJECT

private slots:
    void isDynUpEnabled_impliedByUnknownCapacity();
    // -- Portable paths (#317) -----------------------------------------------

    void portablePaths_roundTripAndRebase()
    {
        const QString root = QStringLiteral("/E/Portable/eMule-Qt");
        const QString old = QStringLiteral("/D/Apps/eMule-Qt");
        // inside the folder: relative; outside: kept
        QCOMPARE(Preferences::toPortablePath(root + QStringLiteral("/config"), root), QStringLiteral("config"));
        QCOMPARE(Preferences::toPortablePath(root, root), QStringLiteral("."));
        QCOMPARE(Preferences::toPortablePath(QStringLiteral("/E/Portable/eMule-Qt2/x"), root),
                 QStringLiteral("/E/Portable/eMule-Qt2/x"));
        QCOMPARE(Preferences::toPortablePath(root + QStringLiteral("/Temp"), QString()),
                 root + QStringLiteral("/Temp"));
        // relative back to absolute
        QCOMPARE(Preferences::fromPortablePath(QStringLiteral("Incoming"), root, {}), root + QStringLiteral("/Incoming"));
        QCOMPARE(Preferences::fromPortablePath(QStringLiteral("."), root, {}), root);
        // older absolute file after a move: follows the folder
        QCOMPARE(Preferences::fromPortablePath(old + QStringLiteral("/Temp"), root, old), root + QStringLiteral("/Temp"));
        QCOMPARE(Preferences::fromPortablePath(old, root, old), root);
        QCOMPARE(Preferences::fromPortablePath(QStringLiteral("/D/Apps/eMule-Qt-other"), root, old),
                 QStringLiteral("/D/Apps/eMule-Qt-other"));
        QCOMPARE(Preferences::fromPortablePath(QStringLiteral("/F/Downloads"), root, old), QStringLiteral("/F/Downloads"));
        // not portable: untouched
        QCOMPARE(Preferences::fromPortablePath(QStringLiteral("Incoming"), QString(), {}), QStringLiteral("Incoming"));
    }

    // -- Defaults -------------------------------------------------------------

    void defaults_general()
    {
        Preferences prefs;
        QCOMPARE(prefs.nick(), QStringLiteral("https://emule-qt.org"));
        QCOMPARE(prefs.autoConnect(), true);
        QCOMPARE(prefs.reconnect(), true);
        QCOMPARE(prefs.filterLANIPs(), true);
    }

    void defaults_network()
    {
        Preferences prefs;
        QCOMPARE(prefs.maxConnections(), static_cast<uint16>(500));
        QCOMPARE(prefs.maxHalfConnections(), static_cast<uint16>(50)); // eMule 2026 bandwidth default
        // Kad: firewalled nodes served as buddy. MFC serves one.
        QCOMPARE(prefs.maxServedBuddies(), static_cast<uint16>(0));   // auto
        QVERIFY(prefs.toIpcMap().contains(QStringLiteral("maxServedBuddies")));
        // Auto: tiered by upload capacity; the default capacity (10 Mbit/s) gives 8
        QCOMPARE(prefs.maxGraphUploadRate(), kDefaultMaxGraphUploadRate);
        QCOMPARE(prefs.servedBuddyLimit(), static_cast<uint16>(8));
        QCOMPARE(Preferences::autoServedBuddies(0), static_cast<uint16>(8));      // unknown
        QCOMPARE(Preferences::autoServedBuddies(1), static_cast<uint16>(4));
        // KiB/s as the wizard stores a line (mbitToKiB)
        QCOMPARE(Preferences::autoServedBuddies(122), static_cast<uint16>(4));      // 1 Mbit/s
        QCOMPARE(Preferences::autoServedBuddies(487), static_cast<uint16>(4));
        QCOMPARE(Preferences::autoServedBuddies(488), static_cast<uint16>(8));      // 4 Mbit/s
        QCOMPARE(Preferences::autoServedBuddies(2441), static_cast<uint16>(16));    // 20 Mbit/s
        QCOMPARE(Preferences::autoServedBuddies(12207), static_cast<uint16>(32));   // 100 Mbit/s
        QCOMPARE(Preferences::autoServedBuddies(61035), static_cast<uint16>(64));   // 500 Mbit/s
        QCOMPARE(Preferences::autoServedBuddies(122069), static_cast<uint16>(64));
        QCOMPARE(Preferences::autoServedBuddies(122070), static_cast<uint16>(128)); // 1 Gbit/s
        prefs.setMaxGraphUploadRate(12500);
        QCOMPARE(prefs.servedBuddyLimit(), static_cast<uint16>(32));
        // In effect: at most a tenth of the connections, never below one
        prefs.setMaxGraphUploadRate(125000);
        QCOMPARE(prefs.servedBuddyLimit(), static_cast<uint16>(50));   // 500 / 10
        prefs.setMaxServedBuddies(500);
        QCOMPARE(prefs.maxServedBuddies(), static_cast<uint16>(128));
        QCOMPARE(prefs.servedBuddyLimit(), static_cast<uint16>(50));
        prefs.setMaxConnections(100);
        QCOMPARE(prefs.servedBuddyLimit(), static_cast<uint16>(10));
        prefs.setMaxConnections(5);
        QCOMPARE(prefs.servedBuddyLimit(), static_cast<uint16>(1));
        QCOMPARE(prefs.maxServedBuddies(), static_cast<uint16>(128));   // the setting stays
        // Default ON: IPv6 peers are a small population and would otherwise be outbid
        // on upload score by the IPv4 majority indefinitely.
        QCOMPARE(prefs.separateIPv6Queue(), false);
        // Default OFF: outgoing IPv6 is pinned to the stable address we advertise.
        QCOMPARE(prefs.ipv6UsePrivacyAddress(), false);
        QCOMPARE(prefs.serverPreferIPv6(), true);
        QVERIFY(prefs.toIpcMap().contains(QStringLiteral("serverPreferIPv6")));
    }

    void defaults_bandwidth()
    {
        Preferences prefs;
        QCOMPARE(prefs.maxUpload(), 500u);
        QCOMPARE(prefs.maxDownload(), 0u);   // unlimited
        QCOMPARE(prefs.maxGraphUploadRate(), 1250u);
        QCOMPARE(prefs.maxGraphDownloadRate(), 12500u);
        QCOMPARE(prefs.minUpload(), 1u);
    }

    /// maxUpload() stores "no limit" as 0; every bandwidth path ported from MFC compares
    /// against UNLIMITED instead (srchybrid normalises in SetMaxUpload). maxUploadLimit()
    /// is the bridge, and the whole upload pipeline depends on it: with the raw 0 the
    /// throttler computes a zero byte budget and UploadQueue derives a zero slot cap.
    void maxUploadLimit_mapsZeroToUnlimited()
    {
        Preferences prefs;

        prefs.setMaxUpload(0);
        QCOMPARE(prefs.maxUpload(), 0u);            // raw pref keeps the storage form
        QCOMPARE(prefs.maxUploadLimit(), UNLIMITED); // callers see MFC's sentinel

        prefs.setMaxUpload(250);
        QCOMPARE(prefs.maxUploadLimit(), 250u);      // a real limit passes through as-is

        // Already-UNLIMITED input must survive untouched, so the two spellings of
        // "no limit" converge rather than one of them wrapping to a tiny number.
        prefs.setMaxUpload(UNLIMITED);
        QCOMPARE(prefs.maxUploadLimit(), UNLIMITED);
    }

    void uploadLine_isTheLimitElseTheCapacity()
    {
        Preferences prefs;
        prefs.setMaxGraphUploadRate(2000);
        prefs.setMaxUpload(250);
        QCOMPARE(prefs.uploadLineKB(), 250u);
        prefs.setMaxUpload(0);
        QCOMPARE(prefs.uploadLineKB(), 2000u);
        QCOMPARE(prefs.maxUploadLimit(), UNLIMITED);   // still no limit of the user's
        prefs.setMaxGraphUploadRate(0);
        QCOMPARE(prefs.uploadLineKB(), UNLIMITED);
        prefs.setMaxGraphUploadRate(kDefaultMaxGraphUploadRate);   // nobody entered it
        QCOMPARE(prefs.uploadLineKB(), UNLIMITED);
    }

    void downloadSplitCapacity_ignoresTheShippedDefault()
    {
        Preferences prefs;
        QCOMPARE(prefs.downloadSplitCapacity(), 0u);
        prefs.setMaxGraphDownloadRate(6000);
        QCOMPARE(prefs.downloadSplitCapacity(), 6000u);
    }

    void defaults_encryption()
    {
        Preferences prefs;
        QCOMPARE(prefs.cryptLayerSupported(), true);
        QCOMPARE(prefs.cryptLayerRequested(), true);
        QCOMPARE(prefs.cryptLayerRequired(), false);
        QCOMPARE(prefs.cryptTCPPaddingLength(), static_cast<uint8>(128));
    }

    void defaults_display()
    {
        Preferences prefs;
        QCOMPARE(prefs.useOriginalIcons(), true);
    }

    void defaults_upnp()
    {
        Preferences prefs;
        QCOMPARE(prefs.enableUPnP(), true);
        QCOMPARE(prefs.closeUPnPOnExit(), true);
    }

    // -- Config directory override (--config) ---------------------------------

    // --config must redirect every configDir() consumer (server.met, nodes.dat,
    // known.met, ...), not just the preferences.yml lookup in main(). Crucially
    // it must NOT be persisted, or a sandboxed test run would rewrite the user's
    // real preferences.yml to point at the sandbox.
    void configDir_honoursAppConfigOverride()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        const auto realDir = QStringLiteral("/tmp/emuleqt-real-config");
        const auto sandbox = tmp.filePath(QStringLiteral("sandbox"));

        Preferences p;
        p.load(file);
        p.setConfigDir(realDir);
        QCOMPARE(p.configDir(), realDir);

        AppConfig::setConfigDirOverride(sandbox);
        QCOMPARE(p.configDir(), sandbox);   // every consumer now redirected

        p.save();
        AppConfig::setConfigDirOverride(QString());  // process-global static

        // The saved file must still name the user's real directory.
        Preferences p2;
        p2.load(file);
        QCOMPARE(p2.configDir(), realDir);
    }

    // The GUI reads the port a core moved to off a reserved one
    void savedIpcPort_readsFile()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        QCOMPARE(Preferences::savedIpcPort(file), uint16(0));   // missing
        Preferences p;
        p.load(file);
        p.setIpcPort(4799);
        QVERIFY(p.save());
        QCOMPARE(Preferences::savedIpcPort(file), uint16(4799));
    }

    // Skips a held port and the avoided ones; a free port is no reserved one
    void freeIpcPort_skipsHeldAndAvoided()
    {
        QTcpServer held;
        QVERIFY(held.listen(QHostAddress::LocalHost, eMule::testing::freePort()));
        const uint16 from = held.serverPort();
        QTcpServer next;
        const bool nextHeld = next.listen(QHostAddress::LocalHost, from + 1);
        const uint16 got = Preferences::freeIpcPort(QString(), from - 1, {uint16(from + 2)});
        QVERIFY(got != 0);
        QVERIFY(got != from && got != from + 2);
        if (nextHeld)
            QVERIFY(got != from + 1);
        QVERIFY(!Preferences::ipcPortReserved(QString(), got));
        QVERIFY(!Preferences::ipcPortReserved(QString(), from));   // in use, not reserved
    }

    // Networks under the global limits: all by default, each switch saved and mirrored alone
    void globalLimitNetworks_defaultOnAndRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences p;
        p.load(file);
        QVERIFY(p.globalLimitUsenet() && p.globalLimitBt() && p.globalLimitHoster());
        p.setBtMaxDownloadKb(700);
        p.setGlobalLimitBt(false);
        p.save();

        Preferences p2;
        p2.load(file);
        QVERIFY(p2.globalLimitUsenet());
        QVERIFY(!p2.globalLimitBt());
        QVERIFY(p2.globalLimitHoster());
        QCOMPARE(p2.btMaxDownloadKb(), uint32{700});   // its own limit is not touched
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("globalLimitBt")).toBool(true), false);
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("globalLimitUsenet")).toBool(false), true);
    }

    // Turtle (alternative speed): its pair replaces the stored limits and a schedule while on,
    // the stored pair stays as it was; saved
    void altSpeed_overridesLimitsAndRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences p;
        p.load(file);
        QVERIFY(!p.altSpeed());
        p.setMaxUpload(100);
        p.setMaxDownload(400);
        p.setScheduledLimits({.maxUpload = 80, .maxDownload = 300});
        p.setAltSpeedUp(10);
        p.setAltSpeedDown(30);
        QCOMPARE(p.maxUpload(), 80u);   // schedule over stored
        p.setAltSpeed(true);
        QCOMPARE(p.maxUpload(), 10u);
        QCOMPARE(p.maxDownload(), 30u);
        QCOMPARE(p.configuredMaxUpload(), 100u);   // untouched
        QCOMPARE(p.configuredMaxDownload(), 400u);
        // the UL:DL ratio holds eD2K + ed3k only, never the global limit
        p.setAltSpeedUp(3);
        QCOMPARE(p.maxDownload(), 30u);
        p.save();

        Preferences p2;
        p2.load(file);
        QVERIFY(p2.altSpeed());
        QCOMPARE(p2.altSpeedUp(), 3u);
        QCOMPARE(p2.altSpeedDown(), 30u);
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("altSpeed")).toBool(), true);
        // GUIs show the pair in force, not the stored one
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("inForceUpload")).toInteger(), 3);
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("inForceDownload")).toInteger(), 30);
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("maxUpload")).toInteger(), 100);
        p2.setAltSpeed(false);
        QCOMPARE(p2.maxUpload(), 100u);
        QCOMPARE(p2.toIpcMap().value(QStringLiteral("inForceUpload")).toInteger(), 100);
    }

    // ipc.upnp: off by default, YAML and IPC round trip; the listen address is shown read-only
    void ipcUPnP_defaultOffAndRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences p;
        p.load(file);
        QVERIFY(!p.ipcUPnP());
        p.setIpcUPnP(true);
        p.save();

        Preferences p2;
        p2.load(file);
        QVERIFY(p2.ipcUPnP());
        const QCborMap map = p2.toIpcMap();
        QCOMPARE(map.value(QStringLiteral("ipcUPnP")).toBool(), true);
        QCOMPARE(map.value(QStringLiteral("ipcListenAddress")).toString(), p2.ipcListenAddress());

        Preferences mirror;
        mirror.updateFromCbor(map);
        QVERIFY(mirror.ipcUPnP());
    }

    // Tray icon + close-to-tray: defaults (icon on, close quits as MFC) and round trip
    void trayOptions_defaultsAndRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences p;
        p.load(file);
        QCOMPARE(p.showTrayIcon(), true);
        QCOMPARE(p.closeToTray(), false);
        QCOMPARE(p.minimizeToTray(), true);
        QCOMPARE(p.xmasIcons(), true);
        p.setShowTrayIcon(false);
        p.setCloseToTray(true);
        p.setXmasIcons(false);
        p.save();

        Preferences p2;
        p2.load(file);
        QCOMPARE(p2.showTrayIcon(), false);
        QCOMPARE(p2.closeToTray(), true);
        QCOMPARE(p2.xmasIcons(), false);
    }

    // #112: validators of automatic downloads survive a restart and stay tied to
    // the URL they came from
    void downloadValidators_roundTripAndUrlBound()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        const QString url = QStringLiteral("https://upd.example.org/ipfilter.zip");
        const HttpValidators v{"\"6ae623cb-2d1503\"", "Sat, 31 Oct 2026 17:22:19 GMT"};

        Preferences p;
        p.load(file);
        p.setDownloadValidators(QStringLiteral("ipfilter"), url, v);
        p.setDownloadValidators(QStringLiteral("servermet"), url, {{"\"s\""}, {}});
        p.save();

        Preferences p2;
        p2.load(file);
        QCOMPARE(p2.downloadValidators(QStringLiteral("ipfilter"), url), v);
        QCOMPARE(p2.downloadValidators(QStringLiteral("servermet"), url).etag, QByteArray("\"s\""));
        QVERIFY(p2.downloadValidators(QStringLiteral("ipfilter"), url + u'x').isEmpty());
        QVERIFY(p2.downloadValidators(QStringLiteral("nodes"), url).isEmpty());

        // Empty validators forget the entry
        p2.setDownloadValidators(QStringLiteral("ipfilter"), url, {});
        p2.save();
        Preferences p3;
        p3.load(file);
        QVERIFY(p3.downloadValidators(QStringLiteral("ipfilter"), url).isEmpty());
        QVERIFY(!p3.downloadValidators(QStringLiteral("servermet"), url).isEmpty());
    }

    // New installs check the IP filter daily (#112)
    void ipFilterUpdateDays_defaultsToOne()
    {
        Preferences p;
        QCOMPARE(p.ipFilterUpdateDays(), 1);
    }

    // #104: --config is one self-contained profile. Its default Incoming/Temp go
    // inside the override dir, and loading prefs creates neither: the GUI loads
    // them too, and it must not leave empty folders under $HOME.
    void configOverride_dataDirsInsideAndNotCreated()
    {
        TempDir tmp;
        const QString sandbox = tmp.filePath(QStringLiteral("profile"));
        AppConfig::setConfigDirOverride(sandbox);
        const auto restore = qScopeGuard([] { AppConfig::setConfigDirOverride(QString()); });

        QCOMPARE(AppConfig::dataBaseDir(), sandbox);

        // Fresh profile: first-run defaults
        Preferences fresh;
        fresh.load(sandbox + QStringLiteral("/preferences.yml"));
        QCOMPARE(fresh.incomingDir(), sandbox + QStringLiteral("/Incoming"));
        QCOMPARE(fresh.tempDirs(), QStringList{sandbox + QStringLiteral("/Temp")});
        QCOMPARE(fresh.configDir(), sandbox);
        QVERIFY(QFile::exists(sandbox + QStringLiteral("/preferences.yml")));
        QVERIFY(!QFileInfo::exists(sandbox + QStringLiteral("/Incoming")));
        QVERIFY(!QFileInfo::exists(sandbox + QStringLiteral("/Temp")));

        // Existing file naming no dirs: same defaults
        const QString file = tmp.filePath(QStringLiteral("seed.yml"));
        QFile seed(file);
        QVERIFY(seed.open(QIODevice::WriteOnly));
        seed.write("general:\n  nick: probe\n");
        seed.close();
        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.incomingDir(), sandbox + QStringLiteral("/Incoming"));
        QCOMPARE(loaded.tempDirs(), QStringList{sandbox + QStringLiteral("/Temp")});

        // The core creates them
        QVERIFY(CoreSession::ensureDataDirectories(fresh.incomingDir(), fresh.tempDirs()));
        QVERIFY(QFileInfo(sandbox + QStringLiteral("/Incoming")).isDir());
        QVERIFY(QFileInfo(sandbox + QStringLiteral("/Temp")).isDir());
    }

    // Without --config the data root stays baseDir()
    void dataBaseDir_defaultsToBaseDir()
    {
        QVERIFY(AppConfig::configDirOverride().isEmpty());
        QCOMPARE(AppConfig::dataBaseDir(), AppConfig::baseDir());
    }

    // GUI and daemon carry different application names. A path built from
    // AppConfigLocation embeds the name, which gave each its own preferences.yml:
    // GUI-acted settings never survived a restart, ipfilter.dat went where the
    // daemon never looked.
    void configDir_sameForGuiAndDaemon()
    {
        const QString savedName = QCoreApplication::applicationName();

        QCoreApplication::setApplicationName(QStringLiteral("GUI"));
        const QString guiConfig = AppConfig::defaultConfigDir();
        const QString guiBase = AppConfig::baseDir();

        QCoreApplication::setApplicationName(QStringLiteral("Core"));
        const QString coreConfig = AppConfig::defaultConfigDir();
        const QString coreBase = AppConfig::baseDir();

        QCoreApplication::setApplicationName(savedName);

        QCOMPARE(guiConfig, coreConfig);
        QCOMPARE(guiBase, coreBase);
#ifndef Q_OS_WIN
        QCOMPARE(coreBase, QDir::homePath() + QStringLiteral("/eMuleQt"));
        QCOMPARE(coreConfig, QDir::homePath() + QStringLiteral("/eMuleQt/Config"));
#endif
    }

    // Bundled data is seeded into AppConfig's directory and read back through
    // Preferences::configDir(). Two answers meant a fresh install found neither
    // server.met nor nodes.dat.
    void configDir_defaultMatchesAppConfig()
    {
        // An existing file that names no directories: the defaults fill in
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        QFile seed(file);
        QVERIFY(seed.open(QIODevice::WriteOnly));
        seed.write("general:\n  nick: probe\n");
        seed.close();

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.configDir(), AppConfig::defaultConfigDir());
        QCOMPARE(loaded.incomingDir(), AppConfig::baseDir() + QStringLiteral("/Incoming"));
        QCOMPARE(loaded.tempDirs(), QStringList{AppConfig::baseDir() + QStringLiteral("/Temp")});
    }

    // YAML only (#388): kept over save and load, not offered to the GUI
    void buddyPingMinutes_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences prefs;
        prefs.load(file);
        QCOMPARE(prefs.buddyPingMinutes(), static_cast<uint16>(4));
        QVERIFY(!prefs.toIpcMap().contains(QStringLiteral("buddyPingMinutes")));
        prefs.setBuddyPingMinutes(2);
        QVERIFY(prefs.save());

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.buddyPingMinutes(), static_cast<uint16>(2));
        loaded.setBuddyPingMinutes(60);
        QCOMPARE(loaded.buddyPingMinutes(), static_cast<uint16>(10));
    }

    // A hand-edited file is the one path past the Options ranges.
    void load_clampsOutOfRangeValues()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        QFile seed(file);
        QVERIFY(seed.open(QIODevice::WriteOnly));
        seed.write("network:\n  maxServedBuddies: -1\n  buddyPingMinutes: 0\n"
                   "bandwidth:\n  uploadSlotTargetRate: 5\n"
                   "transfer:\n  queueSize: 5\n"
                   "serverConnection:\n  deadServerRetries: 500\n  globalSearchCatalogueServers: 500\n"
                   "webserver:\n  sessionTimeout: 0\n");
        seed.close();

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.maxServedBuddies(), static_cast<uint16>(0));   // auto, not wrapped to 32
        QCOMPARE(loaded.buddyPingMinutes(), static_cast<uint16>(1));
        QCOMPARE(loaded.queueSize(), uint32{2000});
        QCOMPARE(loaded.uploadSlotTargetRate(), uint32{12});
        QCOMPARE(loaded.deadServerRetries(), uint32{99});
        QCOMPARE(loaded.globalSearchCatalogueServers(), uint32{99});
        QCOMPARE(loaded.webServerSessionTimeout(), 1);
    }

    // A bare SHA-256 web password is wrapped in PBKDF2 on load and saved that way;
    // the hashes never go out in the IPC map, and a map without them keeps them.
    void webPassword_legacyShaIsWrappedOnLoad()
    {
        const QString adminSha = QString::fromLatin1(
            QCryptographicHash::hash("admin-pw", QCryptographicHash::Sha256).toHex());
        const QString guestSha = QString::fromLatin1(
            QCryptographicHash::hash("guest-pw", QCryptographicHash::Sha256).toHex());

        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        QFile seed(file);
        QVERIFY(seed.open(QIODevice::WriteOnly));
        seed.write("webserver:\n  adminPassword: " + adminSha.toLatin1()
                   + "\n  guestPassword: " + guestSha.toLatin1() + "\n");
        seed.close();

        Preferences loaded;
        loaded.load(file);
        const QString admin = loaded.webServerAdminPassword();
        QVERIFY(admin.startsWith(QStringLiteral("pbkdf2$")));
        QVERIFY(verifyWebPassword(adminSha, admin));
        QVERIFY(!verifyWebPassword(guestSha, admin));
        QVERIFY(verifyWebPassword(guestSha, loaded.webServerGuestPassword()));

        // The next save writes the wrapped value, which loads unchanged
        QVERIFY(loaded.saveTo(file));
        QFile saved(file);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        const QByteArray yaml = saved.readAll();
        QVERIFY(!yaml.contains(adminSha.toLatin1()));
        QVERIFY(yaml.contains("pbkdf2$"));
        Preferences again;
        again.load(file);
        QCOMPARE(again.webServerAdminPassword(), admin);

        // The setter wraps too; empty stays empty
        Preferences set;
        set.setWebServerAdminPassword(adminSha);
        QVERIFY(verifyWebPassword(adminSha, set.webServerAdminPassword()));
        QVERIFY(!isLegacyWebPasswordHash(set.webServerAdminPassword()));
        set.setWebServerGuestPassword(QString());
        QVERIFY(set.webServerGuestPassword().isEmpty());

        // IPC: only whether one is set; loading such a map keeps what is stored
        const QCborMap map = loaded.toIpcMap();
        QVERIFY(!map.contains(QStringLiteral("webServerAdminPassword")));
        QVERIFY(!map.contains(QStringLiteral("webServerGuestPassword")));
        QVERIFY(map.value(QStringLiteral("webServerAdminPasswordSet")).toBool());
        QVERIFY(!Preferences{}.toIpcMap().value(QStringLiteral("webServerAdminPasswordSet")).toBool());
        loaded.updateFromCbor(map);
        QCOMPARE(loaded.webServerAdminPassword(), admin);
    }

    // 0 = automatic and must survive; a set rate round-trips through YAML and IPC
    void uploadSlotTargetRate_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QCOMPARE(prefs.uploadSlotTargetRate(), uint32{0});
        QCOMPARE(prefs.toIpcMap().value(QStringLiteral("uploadSlotTargetRate")).toInteger(-1), 0);

        prefs.setUploadSlotTargetRate(40);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.uploadSlotTargetRate(), uint32{40});

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QCOMPARE(mirror.uploadSlotTargetRate(), uint32{40});
    }

    void showNetworkNames_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences prefs;
        QVERIFY(!prefs.showNetworkNames());   // icons
        prefs.setShowNetworkNames(true);
        QVERIFY(prefs.saveTo(file));
        Preferences loaded;
        loaded.load(file);
        QVERIFY(loaded.showNetworkNames());
    }

    void previewSkipsGaps_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QVERIFY(prefs.previewSkipsGaps());

        prefs.setPreviewSkipsGaps(false);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QVERIFY(!loaded.previewSkipsGaps());

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(!mirror.previewSkipsGaps());
    }

    // ed3k block hash RAM: 0 = auto, clamped; both round-trip through YAML and IPC
    void ed3kHashRam_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QCOMPARE(prefs.ed3kHashRamMiB(), 0);
        QCOMPARE(prefs.ed3kHashCacheLowRamPercent(), 20);
        prefs.setEd3kHashRamMiB(Preferences::kMaxEd3kHashRamMiB + 1);
        QCOMPARE(prefs.ed3kHashRamMiB(), Preferences::kMaxEd3kHashRamMiB);
        prefs.setEd3kHashRamMiB(300);
        prefs.setEd3kHashCacheLowRamPercent(10);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.ed3kHashRamMiB(), 300);
        QCOMPARE(loaded.ed3kHashCacheLowRamPercent(), 10);

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QCOMPARE(mirror.ed3kHashRamMiB(), 300);
        QCOMPARE(mirror.ed3kHashCacheLowRamPercent(), 10);
    }

    // Display options reach a GUI whose preferences.yml is not the core's
    void displayOptions_ipcMirror()
    {
        Preferences core;
        core.setCategoryTabLimit(3);
        core.setCategoryListGroups(false);
        core.setDepth3D(2);
        core.setDownloadBarMode(1);
        core.setShowRatesInTitle(true);
        core.setShowSpeedGraph(false);
        core.setSpeedGraphTimeRangeMin(30);
        core.setFilenameCleanups(QStringLiteral("foo|bar"));
        core.setSimpleCleanupSearchChars({QStringLiteral("x")});
        core.setSimpleCleanupReplaceChars({QStringLiteral("y")});
        core.setShowTrayIcon(false);

        Preferences gui;
        gui.setVideoPlayerCommand(QStringLiteral("vlc"));
        gui.updateFromCbor(core.toIpcMap());
        QCOMPARE(gui.categoryTabLimit(), 3);
        QCOMPARE(gui.categoryListGroups(), false);
        QCOMPARE(gui.depth3D(), 2);
        QCOMPARE(gui.downloadBarMode(), 1);
        QCOMPARE(gui.showRatesInTitle(), true);
        QCOMPARE(gui.showSpeedGraph(), false);
        QCOMPARE(gui.speedGraphTimeRangeMin(), 30u);
        QCOMPARE(gui.filenameCleanups(), QStringLiteral("foo|bar"));
        QCOMPARE(gui.simpleCleanupSearchChars(), QStringList{QStringLiteral("x")});
        QCOMPARE(gui.simpleCleanupReplaceChars(), QStringList{QStringLiteral("y")});
        // the GUI machine's own
        QCOMPARE(gui.showTrayIcon(), true);
        QCOMPARE(gui.videoPlayerCommand(), QStringLiteral("vlc"));

        // 0 = option off
        core.setCategoryTabLimit(0);
        gui.updateFromCbor(core.toIpcMap());
        QCOMPARE(gui.categoryTabLimit(), 0);

        // keys not sent: values stay
        gui.updateFromCbor(QCborMap{});
        QCOMPARE(gui.categoryTabLimit(), 0);
        QCOMPARE(gui.categoryListGroups(), false);
        QCOMPARE(gui.simpleCleanupSearchChars(), QStringList{QStringLiteral("x")});
    }

    // candidate files: YAML only, clamped
    void ed3kCandidateLimits_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QCOMPARE(prefs.ed3kCandidateSources(), 100);
        QCOMPARE(prefs.ed3kCandidateAliasPercent(), 50);
        prefs.setEd3kCandidateSources(0);
        QCOMPARE(prefs.ed3kCandidateSources(), 1);
        prefs.setEd3kCandidateAliasPercent(101);
        QCOMPARE(prefs.ed3kCandidateAliasPercent(), 100);
        prefs.setEd3kCandidateSources(7);
        prefs.setEd3kCandidateAliasPercent(0);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.ed3kCandidateSources(), 7);
        QCOMPARE(loaded.ed3kCandidateAliasPercent(), 0);
    }

    // ed3k.hideFallbackDays: YAML only, 14 by default, 0 = never
    void ed3kHideFallbackDays_yamlOnly()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath(QStringLiteral("preferences.yml"));
        Preferences prefs;
        prefs.load(file);
        QCOMPARE(prefs.ed3kHideFallbackDays(), 14);
        prefs.setEd3kHideFallbackDays(-3);
        QCOMPARE(prefs.ed3kHideFallbackDays(), 0);
        QVERIFY(prefs.save());
        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.ed3kHideFallbackDays(), 0);
    }

    // who may browse the ed3k shares: friends by default, files of the anonymous key left out
    void ed3kBrowse_roundTrips()
    {
        QTemporaryDir dir;
        const QString file = dir.filePath(QStringLiteral("preferences.yml"));
        Preferences prefs;
        prefs.load(file);
        QCOMPARE(prefs.ed3kBrowseAccess(), 1);
        QVERIFY(!prefs.ed3kBrowseAnon());
        prefs.setEd3kBrowseAccess(9);
        QCOMPARE(prefs.ed3kBrowseAccess(), 2);
        prefs.setEd3kBrowseAccess(0);
        prefs.setEd3kBrowseAnon(true);
        QVERIFY(prefs.save());
        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.ed3kBrowseAccess(), 0);
        QVERIFY(loaded.ed3kBrowseAnon());
    }

    // ed3k Kad record store RAM: 0 = engine default, clamped; YAML and IPC round trip
    void ed3kKadStore_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QCOMPARE(prefs.ed3kKadStoreMiB(), 0);
        prefs.setEd3kKadStoreMiB(-5);
        QCOMPARE(prefs.ed3kKadStoreMiB(), 0);
        prefs.setEd3kKadStoreMiB(Preferences::kMaxEd3kKadStoreMiB + 1);
        QCOMPARE(prefs.ed3kKadStoreMiB(), Preferences::kMaxEd3kKadStoreMiB);
        prefs.setEd3kKadStoreMiB(256);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.ed3kKadStoreMiB(), 256);

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QCOMPARE(mirror.ed3kKadStoreMiB(), 256);
    }

    // ed3k far eviction of a full Kad store: default on; YAML and IPC round trip
    void ed3kKadFarEvict_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QVERIFY(prefs.ed3kKadFarEvict());
        prefs.setEd3kKadFarEvict(false);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QVERIFY(!loaded.ed3kKadFarEvict());

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(!mirror.ed3kKadFarEvict());
    }

    // room gateway for phones: default off; YAML and IPC round trip
    void ed3kRoomGateway_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QVERIFY(!prefs.ed3kRoomGateway());
        QCOMPARE(prefs.ed3kRoomGatewayPuzzleBits(), 10);
        prefs.setEd3kRoomGateway(true);
        prefs.setEd3kRoomGatewayPuzzleBits(99);
        QCOMPARE(prefs.ed3kRoomGatewayPuzzleBits(), Preferences::kMaxEd3kGatewayPuzzleBits);
        prefs.setEd3kRoomGatewayPuzzleBits(0);   // off is kept, not the default
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QVERIFY(loaded.ed3kRoomGateway());
        QCOMPARE(loaded.ed3kRoomGatewayPuzzleBits(), 0);

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(mirror.ed3kRoomGateway());
        QCOMPARE(mirror.ed3kRoomGatewayPuzzleBits(), 0);
    }

    // -- BitTorrent -----------------------------------------------------------

    void bittorrent_defaults()
    {
        Preferences prefs;
        QCOMPARE(prefs.btEnabled(), true);
        QCOMPARE(prefs.btListenPort(), uint16{6881});
        QCOMPARE(prefs.btDownloadDir(), QString());
        QCOMPARE(prefs.btStopAfterMetadata(), false);
        QCOMPARE(prefs.btMaxDownloadKb(), uint32{0});
        QCOMPARE(prefs.btMaxUploadKb(), uint32{0});
        QCOMPARE(prefs.btDht(), true);
        QCOMPARE(prefs.btDhtNodesMaxAgeDays(), 30);
        QCOMPARE(prefs.btLsd(), true);
        QCOMPARE(prefs.btLsdWhenBound(), false);
        QCOMPARE(prefs.btPex(), true);
        QCOMPARE(prefs.btEncryption(), 0);
        QCOMPARE(prefs.btMaxActiveDownloads(), 3);
        QCOMPARE(prefs.btMaxActiveSeeds(), 5);
        QCOMPARE(prefs.btSeedRatioPercent(), 100);
        QCOMPARE(prefs.btSeedTimeLimitMinutes(), 0);
        QCOMPARE(prefs.btSeedMinSeeds(), 0);
    }

    // v3: a config from before BT shipped stored `enabled: false` as the default
    void bittorrent_v3SwitchesOn()
    {
        TempDir tmp;
        for (const uint32 version : {2u, 3u}) {
            const auto file = tmp.filePath(QStringLiteral("v%1.yaml").arg(version));
            {
                Preferences prefs;
                prefs.setStartVersion(version);
                prefs.setBtEnabled(false);
                QVERIFY(prefs.saveTo(file));
            }
            Preferences loaded;
            QVERIFY(loaded.load(file));
            QCOMPARE(loaded.btEnabled(), version < 3);
            QCOMPARE(loaded.startVersion(), 9u);
        }
    }

    // v5: MFC default nick replaced once; afterwards any nick is the user's choice
    void mfcDefaultNick_v5Replaced()
    {
        QVERIFY(Preferences::isMfcDefaultNick(QStringLiteral("https://emule-project.net")));
        QVERIFY(Preferences::isMfcDefaultNick(QStringLiteral("http://emule-project.net")));
        QVERIFY(Preferences::isMfcDefaultNick(QStringLiteral("https://www.emule-project.net")));
        QVERIFY(Preferences::isMfcDefaultNick(QStringLiteral("https://www150.emule-project.com")));
        QVERIFY(Preferences::isMfcDefaultNick(QStringLiteral("https://emule.sf.net")));
        QVERIFY(Preferences::isMfcDefaultNick(QStringLiteral("https://sourceforge.net/projects/emule/")));
        QVERIFY(!Preferences::isMfcDefaultNick(Preferences::defaultNick()));
        QVERIFY(!Preferences::isMfcDefaultNick(QStringLiteral("emule-project.net fan")));

        TempDir tmp;
        for (const uint32 version : {4u, 5u}) {
            const auto file = tmp.filePath(QStringLiteral("nick%1.yaml").arg(version));
            {
                Preferences prefs;
                prefs.setStartVersion(version);
                prefs.setNick(QStringLiteral("https://emule-project.net"));
                QVERIFY(prefs.saveTo(file));
            }
            Preferences loaded;
            QVERIFY(loaded.load(file));
            QCOMPARE(loaded.nick(), version < 5 ? Preferences::defaultNick()
                                                : QStringLiteral("https://emule-project.net"));
            QCOMPARE(loaded.startVersion(), 9u);
        }
    }

    // v7: hoster streams old default 2 raised to 8 once; other values kept
    void hosterStreams_v7Raised()
    {
        QCOMPARE(Ed3kHosterPrefs{}.maxStreams, uint32{8});
        TempDir tmp;
        for (const auto& [version, stored, expected] :
             {std::tuple{6u, 2u, 8u}, std::tuple{6u, 3u, 3u}, std::tuple{7u, 2u, 2u}}) {
            const auto file = tmp.filePath(QStringLiteral("streams%1-%2.yaml").arg(version).arg(stored));
            {
                Preferences prefs;
                prefs.setStartVersion(version);
                Ed3kHosterPrefs h = prefs.ed3kHoster();
                h.maxStreams = stored;
                prefs.setEd3kHoster(h);
                QVERIFY(prefs.saveTo(file));
            }
            Preferences loaded;
            QVERIFY(loaded.load(file));
            QCOMPARE(loaded.ed3kHoster().maxStreams, uint32(expected));
            QCOMPARE(loaded.startVersion(), 9u);
        }
    }

    // v8: ed3k LAN peers unlimited by default; a stored old default off turned on once
    void ed3kLanUnlimited_v8On()
    {
        QCOMPARE(Preferences{}.ed3kLanUnlimited(), true);
        TempDir tmp;
        for (const uint32 version : {7u, 8u}) {
            const auto file = tmp.filePath(QStringLiteral("lan%1.yaml").arg(version));
            {
                Preferences prefs;
                prefs.setStartVersion(version);
                prefs.setEd3kLanUnlimited(false);
                QVERIFY(prefs.saveTo(file));
            }
            Preferences loaded;
            QVERIFY(loaded.load(file));
            QCOMPARE(loaded.ed3kLanUnlimited(), version < 8);
            QCOMPARE(loaded.startVersion(), 9u);
        }
    }

    // LAN discovery default off
    void ed3kLan_defaultOff()
    {
        QCOMPARE(Preferences{}.ed3kLan(), false);
    }

    // eD2K Kad's open port as proof for ed3k: default on, off through YAML and the IPC map
    void ed3kKadOpenProof_defaultOnAndRoundTrip()
    {
        QCOMPARE(Preferences{}.ed3kKadOpenProof(), true);
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("kadproof.yaml"));
        {
            Preferences prefs;
            QVERIFY(prefs.load(file));
            prefs.setEd3kKadOpenProof(false);
            QVERIFY(prefs.save());
        }
        Preferences prefs;
        QVERIFY(prefs.load(file));
        QVERIFY(!prefs.ed3kKadOpenProof());
        QCOMPARE(prefs.toIpcMap().value(QStringLiteral("ed3kKadOpenProof")).toBool(true), false);
    }

    // a server's index node: default off, through YAML and the IPC map
    void ed3kAutoIndexNode_defaultOffAndRoundTrip()
    {
        QCOMPARE(Preferences{}.ed3kAutoIndexNode(), false);
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("autoindex.yaml"));
        {
            Preferences prefs;
            QVERIFY(prefs.load(file));
            prefs.setEd3kAutoIndexNode(true);
            QVERIFY(prefs.save());
        }
        Preferences prefs;
        QVERIFY(prefs.load(file));
        QVERIFY(prefs.ed3kAutoIndexNode());
        QCOMPARE(prefs.toIpcMap().value(QStringLiteral("ed3kAutoIndexNode")).toBool(), true);
    }

    // Every key through YAML and the IPC map, non-default values throughout
    void bittorrent_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("bt.yaml"));
        {
            Preferences prefs;
            prefs.setStartVersion(3);   // past the v3 switch-on
            prefs.setBtEnabled(false);
            prefs.setBtListenPort(51413);
            prefs.setBtDownloadDir(QStringLiteral("/tmp/torrents"));
            prefs.setBtMaxDownloadKb(2048);
            prefs.setBtMaxUploadKb(256);
            prefs.setBtDht(false);
            prefs.setBtLsd(false);
            prefs.setBtLsdWhenBound(true);
            prefs.setBtPex(false);
            prefs.setBtEncryption(1);
            prefs.setBtMaxActiveDownloads(7);
            prefs.setBtMaxActiveSeeds(0);
            prefs.setBtSeedRatioPercent(250);
            prefs.setBtSeedTimeLimitMinutes(1440);
            prefs.setBtSeedMinSeeds(2);
            prefs.setBtAntiLeech(true);
            prefs.setBtAntiLeechSkipPrivate(false);
            prefs.setBtBanLeecherClients(true);
            prefs.setBtIpFilter(true);
            prefs.setBtIpFilterUrl(QStringLiteral(" https://example.org/bt.txt "));
            prefs.setBtIpFilterAutoUpdate(true);
            prefs.setBtIpFilterUpdateDays(12);
            prefs.setBtIpFilterLastUpdate(1'700'000'000);
            prefs.setBtI2pMode(Preferences::kBtI2pExternal);
            prefs.setBtI2pHost(QStringLiteral("10.0.0.5"));
            prefs.setBtI2pPort(7660);
            prefs.setBtI2pMixed(true);
            prefs.setBtI2pOnlyNew(true);
            prefs.setBtStopAfterMetadata(true);
            prefs.setBtI2pEd3kJoin(false);
            prefs.setBtI2pTunnelLength(2);
            prefs.setBtI2pTunnelQuantity(5);
            prefs.setBtPublicTrackers({QStringLiteral("udp://t.example:1337/announce"), QStringLiteral(" udp://t.example:1337/announce ")});
            prefs.setBtI2pTrackers({QStringLiteral("http://a.i2p/a"), QStringLiteral(" http://b.i2p/a "),
                                    QStringLiteral("http://a.i2p/a")});
            prefs.setBtI2pRouterPort(23456);
            prefs.setBtI2pShare(10);
            prefs.setBtI2pBrowserProxy(true);
            prefs.setBtI2pBrowserProxyAddress(QStringLiteral(" 192.0.2.7 "));
            prefs.setBtI2pBrowserProxyPort(4545);
            prefs.setBtI2pStatusPage(true);
            prefs.setBtI2pStatusPagePort(7171);
            prefs.setBtI2pStatusPageUser(QStringLiteral(" admin "));
            prefs.setBtI2pStatusPagePassword(QStringLiteral("pa ss"));
            QVERIFY(prefs.saveTo(file));
        }
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(f.readAll().contains("bittorrent:"));
        f.close();

        Preferences loaded;
        QVERIFY(loaded.load(file));
        const auto check = [](const Preferences& p) {
            QCOMPARE(p.btEnabled(), false);
            QCOMPARE(p.btListenPort(), uint16{51413});
            QCOMPARE(p.btDownloadDir(), QStringLiteral("/tmp/torrents"));
            QCOMPARE(p.btMaxDownloadKb(), uint32{2048});
            QCOMPARE(p.btMaxUploadKb(), uint32{256});
            QCOMPARE(p.btDht(), false);
            QCOMPARE(p.btLsd(), false);
            QCOMPARE(p.btPex(), false);
            QCOMPARE(p.btEncryption(), 1);
            QCOMPARE(p.btMaxActiveDownloads(), 7);
            QCOMPARE(p.btMaxActiveSeeds(), 0);
            QCOMPARE(p.btSeedRatioPercent(), 250);
            QCOMPARE(p.btSeedTimeLimitMinutes(), 1440);
            QCOMPARE(p.btSeedMinSeeds(), 2);
            QCOMPARE(p.btAntiLeech(), true);
            QCOMPARE(p.btBanLeecherClients(), true);
            QCOMPARE(p.btAntiLeechSkipPrivate(), false);
            QCOMPARE(p.btIpFilter(), true);
            QCOMPARE(p.btIpFilterUrl(), QStringLiteral("https://example.org/bt.txt"));
            QCOMPARE(p.btIpFilterAutoUpdate(), true);
            QCOMPARE(p.btIpFilterUpdateDays(), 12);
            QCOMPARE(p.btIpFilterLastUpdate(), qint64{1'700'000'000});
            QCOMPARE(p.btI2pMode(), Preferences::kBtI2pExternal);
            QCOMPARE(p.btI2pHost(), QStringLiteral("10.0.0.5"));
            QCOMPARE(p.btI2pPort(), uint16{7660});
            QCOMPARE(p.btI2pMixed(), true);
            QCOMPARE(p.btI2pOnlyNew(), true);
            QCOMPARE(p.btStopAfterMetadata(), true);
            QCOMPARE(p.btI2pEd3kJoin(), false);
            QCOMPARE(p.btI2pTunnelLength(), 2);
            QCOMPARE(p.btI2pTunnelQuantity(), 5);
            // trimmed, duplicates dropped
            QCOMPARE(p.btI2pTrackers(), (QStringList{QStringLiteral("http://a.i2p/a"), QStringLiteral("http://b.i2p/a")}));
            QCOMPARE(p.btPublicTrackers(), QStringList{QStringLiteral("udp://t.example:1337/announce")});
            QCOMPARE(p.btI2pRouterPort(), uint16{23456});
            QCOMPARE(p.btI2pShare(), 10);
            QCOMPARE(p.btI2pBrowserProxy(), true);
            QCOMPARE(p.btI2pBrowserProxyPort(), uint16{4545});
            QCOMPARE(p.btI2pStatusPage(), true);
            QCOMPARE(p.btI2pStatusPagePort(), uint16{7171});
            QCOMPARE(p.btI2pStatusPageUser(), QStringLiteral("admin"));
            QCOMPARE(p.btI2pStatusPagePassword(), QStringLiteral("pa ss"));
        };
        check(loaded);
        // YAML only, not over IPC
        QCOMPARE(loaded.btI2pBrowserProxyAddress(), QStringLiteral("192.0.2.7"));
        QCOMPARE(loaded.btLsdWhenBound(), true);
        if (QTest::currentTestFailed())
            return;

        const QCborMap map = loaded.toIpcMap();
        QCOMPARE(map.value(QStringLiteral("btListenPort")).toInteger(), 51413);
        QCOMPARE(map.value(QStringLiteral("btSeedRatioPercent")).toInteger(), 250);
        Preferences mirror;
        mirror.updateFromCbor(map);
        check(mirror);
        if (QTest::currentTestFailed())
            return;

        // An older daemon's map has no bt keys: the GUI keeps the defaults
        Preferences gui;
        gui.updateFromCbor(QCborMap{});
        QCOMPARE(gui.btListenPort(), uint16{6881});
        QCOMPARE(gui.btDht(), true);
        QCOMPARE(gui.btMaxActiveDownloads(), 3);
        QCOMPARE(gui.btSeedRatioPercent(), 100);
        QCOMPARE(gui.btI2pMode(), Preferences::kBtI2pOff);
        // anti-leech: all off, the list's URL filled in
        QCOMPARE(gui.btAntiLeech(), false);
        QCOMPARE(gui.btBanLeecherClients(), false);
        QCOMPARE(gui.btAntiLeechSkipPrivate(), true);
        QCOMPARE(gui.btIpFilter(), false);
        QCOMPARE(gui.btIpFilterAutoUpdate(), false);
        QCOMPARE(gui.btIpFilterUrl(), QString(Preferences::kDefaultBtIpFilterUrl));
        QCOMPARE(gui.btI2pEd3kJoin(), true);
        QCOMPARE(gui.btI2pTrackers(), Preferences::defaultBtI2pTrackers());
        QCOMPARE(gui.btPublicTrackers(), Preferences::defaultBtPublicTrackers());
    }

    // user deleted every suggested tracker: must not come back as defaults
    void btI2pTrackers_emptyListStaysEmpty()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("i2p-empty.yaml"));
        {
            Preferences prefs;
            prefs.setBtI2pTrackers({});
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.btI2pTrackers().isEmpty());
    }

    // unedited profiles move to the new defaults, edited ones stay
    void btI2pTrackers_migratesOnlyUnedited()
    {
        const QStringList oldDefault{
            QStringLiteral("http://btrackrqkjp6kgelov5a3uxisis77ofxqt5nvy5hvvtoybjpmq4q.b32.i2p/announce"),
            QStringLiteral("http://qimlze77z7w32lx2ntnwkuqslrzlsqy7774v3urueuarafyqik5a.b32.i2p:80/a"),
            QStringLiteral("http://opentracker.dg2.i2p:80/a"),
            QStringLiteral("http://opentracker.r4sas.i2p:80/a"),
            QStringLiteral("http://opentracker.simp.i2p:80/a"),
            QStringLiteral("http://opentracker.skank.i2p:80/a"),
            QStringLiteral("http://opentracker.eeptorrent.i2p:80/a"),
            QStringLiteral("http://opentracker.fattydove.i2p:80/a"),
            QStringLiteral("http://freetracker.i2p:7331/announce"),
            QStringLiteral("http://nyaaplus.i2p:80/announce"),
            QStringLiteral("http://sigmatracker.i2p:80/a"),
            QStringLiteral("http://tracker.insulaocculta.i2p/a"),
            QStringLiteral("http://tracker.nyaa2p.i2p:80/announce"),
            QStringLiteral("http://yet-another-public-tracker.i2p/announce"),
        };
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("i2p-migrate.yaml"));
        const auto reload = [&](const QStringList& saved) {
            Preferences prefs;
            prefs.setBtI2pTrackers(saved);
            if (!prefs.saveTo(file))
                return QStringList{QStringLiteral("save failed")};
            Preferences loaded;
            if (!loaded.load(file))
                return QStringList{QStringLiteral("load failed")};
            return loaded.btI2pTrackers();
        };

        QCOMPARE(reload(oldDefault), Preferences::defaultBtI2pTrackers());
        // one entry removed = edited
        QStringList edited = oldDefault;
        edited.removeLast();
        QCOMPARE(reload(edited), edited);
        const QStringList custom{QStringLiteral("http://mine.i2p/a")};
        QCOMPARE(reload(custom), custom);

        // current defaults aren't written, so the next version's list applies
        QCOMPARE(reload(Preferences::defaultBtI2pTrackers()), Preferences::defaultBtI2pTrackers());
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(!f.readAll().contains(Preferences::defaultBtI2pTrackers().first().toUtf8()));
    }

    // single transfer mode (ed3k only): per network, through YAML and IPC; in effect only with ed3k
    void singleTransfer_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("single.yaml"));
        {
            Preferences prefs;
            prefs.setStartVersion(3);
            prefs.setBtSingleTransfer(true);
            prefs.setUsenetEnabled(true);
            prefs.setUsenetSingleTransfer(true);
            Ed3kHosterPrefs h = prefs.ed3kHoster();
            h.singleTransfer = true;
            prefs.setEd3kHoster(h);
            prefs.setSingleTransferPaused({QStringLiteral("torrent|bt:v1:AB"), QStringLiteral("usenet|x-1")});
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.btSingleTransfer());
        QVERIFY(loaded.usenetSingleTransfer());
        QVERIFY(loaded.ed3kHoster().singleTransfer);
        QCOMPARE(loaded.singleTransferPaused(),
                 (QStringList{QStringLiteral("torrent|bt:v1:AB"), QStringLiteral("usenet|x-1")}));

        // the GUI mirror; the paused list stays in the daemon
        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(mirror.btSingleTransfer());
        QVERIFY(mirror.usenetSingleTransfer());
        QVERIFY(mirror.ed3kHoster().singleTransfer);
        QVERIFY(mirror.singleTransferPaused().isEmpty());

        // in effect only while ed3k and the network are on
        loaded.setEd3kEnabled(true);
        loaded.setBtEnabled(true);
        QVERIFY(loaded.btSingleTransferOn());
        QVERIFY(loaded.usenetSingleTransferOn());
        loaded.setUsenetEnabled(false);
        QVERIFY(!loaded.usenetSingleTransferOn());
        loaded.setEd3kEnabled(false);
        QVERIFY(!loaded.btSingleTransferOn());
        QVERIFY(!loaded.hosterSingleTransferOn());

        // off by default, also for an older daemon's map
        Preferences gui;
        gui.updateFromCbor(QCborMap{});
        QVERIFY(!gui.btSingleTransfer());
        QVERIFY(!gui.usenetSingleTransfer());
        QVERIFY(!Preferences().ed3kHoster().singleTransfer);
    }

    // hoster proxy (proxy.md §2, §3, §10.1): per-account fields and the store settings, YAML and IPC
    void hosterProxy_roundTrip()
    {
        const Ed3kHosterPrefs def;
        QCOMPARE(def.proxyCache, 50ULL << 30);
        QVERIFY(def.proxyCacheSeed);
        QCOMPARE(def.proxyFloor, quint64(3'000'000));
        QCOMPARE(def.proxyMaxSize, 8ULL << 30);
        const Ed3kHosterAccount acc0;
        QVERIFY(acc0.proxy);
        QCOMPARE(acc0.proxyShare, 50);
        QCOMPARE(acc0.proxyFallbackCap, 40ULL << 30);
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("proxy.yaml"));
        {
            Preferences prefs;
            Ed3kHosterPrefs h = prefs.ed3kHoster();
            Ed3kHosterAccount a{QStringLiteral("hoster.example"), QStringLiteral("me"), {}};
            a.proxy = false;
            a.proxyShare = 30;
            a.proxyReserve = 5ULL << 30;
            a.proxyFallbackCap = 7ULL << 30;
            h.accounts = {a};
            h.proxyCache = 0;
            h.proxyCacheSeed = false;
            h.proxyFloor = 3'500'000;
            h.proxyMaxSize = 4ULL << 30;
            h.proxyCacheDir = QStringLiteral("/data/proxy");
            h.proxyDeny = QStringLiteral("*.exe;bad*");
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        const Ed3kHosterPrefs h = loaded.ed3kHoster();
        QCOMPARE(h.accounts.size(), 1);
        QVERIFY(!h.accounts.at(0).proxy);
        QCOMPARE(h.accounts.at(0).proxyShare, 30);
        QCOMPARE(h.accounts.at(0).proxyReserve, 5ULL << 30);
        QCOMPARE(h.accounts.at(0).proxyFallbackCap, 7ULL << 30);
        QCOMPARE(h.proxyCache, quint64(0));
        QVERIFY(!h.proxyCacheSeed);
        QCOMPARE(h.proxyFloor, quint64(3'500'000));
        QCOMPARE(h.proxyMaxSize, 4ULL << 30);
        QCOMPARE(h.proxyCacheDir, QStringLiteral("/data/proxy"));
        // the GUI mirror gets them over IPC
        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QCOMPARE(mirror.ed3kHoster().accounts.size(), 1);
        QCOMPARE(mirror.ed3kHoster().accounts.at(0).proxyShare, 30);
        QVERIFY(!mirror.ed3kHoster().accounts.at(0).proxy);
        QCOMPARE(mirror.ed3kHoster().proxyFloor, quint64(3'500'000));
        QCOMPARE(mirror.ed3kHoster().proxyCacheDir, QStringLiteral("/data/proxy"));
        QCOMPARE(h.proxyDeny, QStringLiteral("*.exe;bad*"));
        QCOMPARE(mirror.ed3kHoster().proxyDeny, h.proxyDeny);
    }

    // "Find links on ed3k": on by default, off survives YAML and IPC
    void hosterFindOnEd3k_roundTrip()
    {
        QVERIFY(Ed3kHosterPrefs{}.findOnEd3k);
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("find.yaml"));
        {
            Preferences prefs;
            Ed3kHosterPrefs h = prefs.ed3kHoster();
            h.findOnEd3k = false;
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(!loaded.ed3kHoster().findOnEd3k);
        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(!mirror.ed3kHoster().findOnEd3k);
    }

    // skip the bound interface: off by default, downloads (JD) and uploads (lockerup) apart
    void hosterDirect_roundTrip()
    {
        const Ed3kHosterPrefs def;
        QVERIFY(!def.direct);
        QVERIFY(!def.upload.direct);
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("direct.yaml"));
        {
            Preferences prefs;
            Ed3kHosterPrefs h = prefs.ed3kHoster();
            h.direct = true;
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.ed3kHoster().direct);
        QVERIFY(!loaded.ed3kHoster().upload.direct);
        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(mirror.ed3kHoster().direct);
        QVERIFY(!mirror.ed3kHoster().upload.direct);
        // the upload one alone, as the upload page sends it
        QCborMap up;
        up.insert(QStringLiteral("ed3kHosterUploadDirect"), true);
        mirror.updateFromCbor(up);
        QVERIFY(mirror.ed3kHoster().upload.direct);
        QVERIFY(mirror.toIpcMap().value(QStringLiteral("ed3kHosterUploadDirect")).toBool());
    }

    // http:// upload servers: allowed unless switched off
    void hosterUploadPlainHttp_roundTrip()
    {
        QVERIFY(Ed3kHosterPrefs{}.upload.plainHttp);
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("plain.yaml"));
        Preferences prefs;
        QCborMap off;
        off.insert(QStringLiteral("ed3kHosterUploadPlainHttp"), false);
        prefs.updateFromCbor(off);
        QVERIFY(!prefs.ed3kHoster().upload.plainHttp);
        QVERIFY(prefs.saveTo(file));
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(!loaded.ed3kHoster().upload.plainHttp);
        QVERIFY(!loaded.toIpcMap().value(QStringLiteral("ed3kHosterUploadPlainHttp")).toBool(true));
    }

    // buying through hoster proxies: nothing is spent by itself unless the user says so
    void hosterProxyBuy_roundTrip()
    {
        const Ed3kHosterPrefs def;
        QCOMPARE(def.proxyBuy, 1);
        QCOMPARE(def.proxyBuyRootlessCap, 8ULL << 30);
        QVERIFY(def.proxyBuySamples);
        QCOMPARE(def.proxyBuyDayCap, quint64(0));
        QCOMPARE(def.proxyBuyMaxPrice, quint64(3'000'000));
        {
            // never below 3 credits per MiB
            Preferences low;
            low.updateFromCbor(QCborMap{{QStringLiteral("ed3kHosterProxyBuyMaxPrice"), qint64(2'000'000)},
                                        {QStringLiteral("ed3kHosterProxyFloor"), qint64(1'000'000)}});
            QCOMPARE(low.ed3kHoster().proxyBuyMaxPrice, quint64(3'000'000));
            QCOMPARE(low.ed3kHoster().proxyFloor, quint64(3'000'000));
            low.setTempDirs({QStringLiteral("/data/temp")});
            QCOMPARE(low.hosterProxyTempDir(), QStringLiteral("/data/temp/HosterProxy"));
        }
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("proxybuy.yaml"));
        {
            Preferences prefs;
            Ed3kHosterPrefs h = prefs.ed3kHoster();
            h.proxyBuy = 2;
            h.proxyBuyMaxPrice = 3'250'000;
            h.proxyBuyRootlessCap = 0;
            h.proxyBuyDayCap = 5'000'000;
            h.proxyBuySamples = false;
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        for (const Ed3kHosterPrefs& h : {loaded.ed3kHoster(), mirror.ed3kHoster()}) {
            QCOMPARE(h.proxyBuy, 2);
            QCOMPARE(h.proxyBuyMaxPrice, quint64(3'250'000));
            QCOMPARE(h.proxyBuyRootlessCap, quint64(0));
            QCOMPARE(h.proxyBuyDayCap, quint64(5'000'000));
            QVERIFY(!h.proxyBuySamples);
        }
    }

    // v9: the public ledger where none was set; after it an emptied one stays off
    void ed3kCredit_v9PublicLedger()
    {
        const QString other = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
        const QStringList own{QStringLiteral("https://example.org/rpc")};
        const QStringList ours{Ed3kCreditPrefs::kPublicRpc};
        TempDir tmp;
        int n = 0;
        const auto reload = [&](uint32 version, uint64 chain, const QString& contract, const QStringList& rpc, Preferences& out) {
            const auto file = tmp.filePath(QStringLiteral("ledger%1.yaml").arg(n++));
            Preferences prefs;
            prefs.setStartVersion(version);
            Ed3kCreditPrefs c;
            c.chainId = chain;
            c.contract = contract;
            prefs.setEd3kCredit(c);
            prefs.setEd3kCreditRpc(rpc);
            return prefs.saveTo(file) && out.load(file) && out.startVersion() == 9u;
        };
        Preferences unset, ownRpc, ownLedger, off;
        QVERIFY(reload(8, 0, {}, {}, unset));
        QVERIFY(unset.ed3kCredit().isPublicLedger());
        QCOMPARE(unset.ed3kCreditRpc(), ours);
        QVERIFY(reload(8, 0, {}, own, ownRpc));
        QVERIFY(ownRpc.ed3kCredit().isPublicLedger());
        QCOMPARE(ownRpc.ed3kCreditRpc(), own);
        QVERIFY(reload(8, 31337, other, {}, ownLedger));
        QCOMPARE(ownLedger.ed3kCredit().contract, other);
        QVERIFY(ownLedger.ed3kCreditRpc().isEmpty());
        QVERIFY(reload(9, 0, {}, {}, off));
        QCOMPARE(off.ed3kCredit().chainId, uint64{0});
        QVERIFY(off.ed3kCredit().contract.isEmpty());
        QVERIFY(off.ed3kCreditRpc().isEmpty());
    }

    // credit.md §6.10: only a retired address moves, at its time; the public one stays public
    void ed3kCredit_ledgerMoves()
    {
        auto& moves = Ed3kCreditPrefs::ledgerMoves();
        const auto restore = qScopeGuard([&moves, was = moves] { moves = was; });
        for (const Ed3kLedgerMove& m : moves) {
            QVERIFY(m.chainId != 0 && m.from.size() == 42 && m.to.size() == 42);
            QVERIFY(m.from.compare(m.to, Qt::CaseInsensitive) != 0);
            QVERIFY(m.switchAt > 0 && m.switchAt <= m.settleUntil);
        }
        const QString b = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
        const QString c = QStringLiteral("0xe7f1725e7734ce288f8367e1bb143e90bb3f0512");
        const uint64 chain = Ed3kCreditPrefs::kPublicChainId;
        moves = {{chain, Ed3kCreditPrefs::kPublicContract, b, 100, 200}, {chain, b, c, 300, 400}, {31337, b, c, 1, 2}};
        Ed3kCreditPrefs p = Ed3kCreditPrefs::publicLedger();
        QVERIFY(!p.dueMove(99));
        QVERIFY(p.dueMove(100));
        QCOMPARE(p.dueMove(100)->to, b);
        p.contract = b.toUpper().replace(u'X', u'x');
        QVERIFY(p.isPublicLedger());
        QVERIFY(!p.dueMove(299));
        QCOMPARE(p.dueMove(300)->to, c);
        p.contract = c;
        QVERIFY(p.isPublicLedger());
        QVERIFY(!p.dueMove(1000));
        // the same address on another chain is another ledger
        p.chainId = 1;
        p.contract = b;
        QVERIFY(!p.isPublicLedger());
        QVERIFY(!p.dueMove(1000));
    }

    void ed3kCredit_roundTrip()
    {
        // no switch; the public ledger is the default
        QVERIFY(Preferences().ed3kCredit().isPublicLedger());
        QCOMPARE(Preferences().ed3kCreditRpc(), QStringList{Ed3kCreditPrefs::kPublicRpc});
        QVERIFY(!Ed3kCreditPrefs{}.isPublicLedger());

        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("ed3k.yaml"));
        Ed3kCreditPrefs c;
        c.chainId = 18'446'744'073'709'551'000ULL;   // above INT64_MAX: text over IPC
        c.contract = QStringLiteral("0x5fbdb2315678afecb367f032d93f642f64180aa3");
        c.quorum = 3;
        c.bidMaxPrice = 3'500'000;
        c.sellFloor = 2'500'000;
        c.sellSlots = 4;
        QVERIFY(c.useCredits);   // on by default
        c.useCredits = false;
        {
            Preferences prefs;
            prefs.setEd3kCredit(c);
            QVERIFY(prefs.saveTo(file));
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.ed3kCredit() == c);

        // useCredits is YAML only: not sent, and a mirror keeps its own
        QVERIFY(!loaded.toIpcMap().contains(QStringLiteral("ed3kCreditUseCredits")));
        Preferences mirror;
        Ed3kCreditPrefs own;
        own.useCredits = false;
        mirror.setEd3kCredit(own);
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(mirror.ed3kCredit() == c);

        // one IPC key at a time, as SetPreferences applies them; junk keeps the value
        Ed3kCreditPrefs k = c;
        QVERIFY(Preferences::applyEd3kCreditKey(k, QStringLiteral("ed3kCreditQuorum"), QCborValue(99)));
        QCOMPARE(k.quorum, uint32{16});
        QVERIFY(Preferences::applyEd3kCreditKey(k, QStringLiteral("ed3kCreditChainId"), QCborValue(QStringLiteral("x"))));
        QCOMPARE(k.chainId, c.chainId);
        QVERIFY(!Preferences::applyEd3kCreditKey(k, QStringLiteral("ed3kLan"), QCborValue(true)));
        // regular priority: never below 2 credits per MiB
        QVERIFY(Preferences::applyEd3kCreditKey(k, QStringLiteral("ed3kCreditSellFloor"), QCborValue(0)));
        QCOMPARE(k.sellFloor, uint64{2'000'000});
    }

    void hosterDownloadsOn_needsBothSwitches()
    {
        // hosters run on the ed3k node: the Hoster tab, the resolver unpack and the Java
        // fetch follow both switches (#88)
        Preferences p;
        Ed3kHosterPrefs h = p.ed3kHoster();
        for (const bool node : {false, true})
            for (const bool hoster : {false, true}) {
                p.setEd3kEnabled(node);
                h.enabled = hoster;
                p.setEd3kHoster(h);
                QCOMPARE(p.hosterDownloadsOn(), node && hoster);
            }
    }

    void ed3kHoster_roundTrip()
    {
        // hoster downloads on by default, like the ed3k node they run on (#88); vouched links
        // published by default (user's choice)
        const Preferences defaults;
        const Ed3kHosterPrefs none = defaults.ed3kHoster();
        QVERIFY(none.enabled);
        QVERIFY(defaults.ed3kEnabled());
        QVERIFY(defaults.hosterDownloadsOn());
        QVERIFY(none.publishLinks);
        QVERIFY(none.accounts.isEmpty());
        QVERIFY(none.sharedPluginDir.isEmpty());   // per instance
        QVERIFY(none.autoUpdate);                   // plugin updates on, daily
        QCOMPARE(none.autoUpdateHours, 24);
        QCOMPARE(none.maxSharedLinkFiles, 20000);
        QCOMPARE(none.writeBacklogMB, 64);

        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("hoster.yaml"));
        Ed3kHosterPrefs h;
        h.enabled = true;
        h.java = QStringLiteral("/opt/jdk/bin/java");
        h.autoJava = false;
        h.maxStreams = 3;
        h.maxPerHoster = 2;
        h.askPuzzles = false;
        h.publishLinks = false;
        h.fromPeers = false;
        h.sharedPluginDir = QStringLiteral("/srv/emuleqt/resolver");
        h.autoUpdate = false;
        h.autoUpdateHours = 6;
        h.maxSharedLinkFiles = 12345;
        h.writeBacklogMB = 16;
        h.accounts = {{QStringLiteral("rapidgator.net"), QStringLiteral("me"), QStringLiteral("s3cret")}};
        // the upload key (hoster uploads) is kept apart from the password, encrypted like it
        h.accounts[0].uploadKey = QStringLiteral("upk3y");
        h.accounts[0].hasUploadKey = true;
        h.accounts[0].chunkedUpload = true;   // opt-in chunked uploads round-trip
        // a browser login's session (OAuth token) is kept, encrypted like the password
        h.debrid = {{QStringLiteral("real-debrid.com"), QStringLiteral("me"), QStringLiteral("pw"),
                     QByteArrayLiteral(R"({"rd_token":"t0k3n"})")}};
        {
            Preferences prefs;
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        // the password is written encrypted, never in clear
        QFile raw(file);
        QVERIFY(raw.open(QIODevice::ReadOnly));
        const QByteArray yaml = raw.readAll();
        QVERIFY(!yaml.contains("s3cret"));
        QVERIFY(!yaml.contains("t0k3n"));
        QVERIFY(!yaml.contains("upk3y"));
        QVERIFY(yaml.contains("uploadKeyEncrypted"));
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QCOMPARE(loaded.ed3kHoster().maxSharedLinkFiles, 12345);
        QCOMPARE(loaded.ed3kHoster().writeBacklogMB, 16);
        QVERIFY(loaded.ed3kHoster() == h);

        // IPC carries no password; an account without one keeps the stored password
        const QCborMap ipc = loaded.toIpcMap();
        const QCborMap acc = ipc.value(QStringLiteral("ed3kHosterAccounts")).toArray().at(0).toMap();
        QVERIFY(!acc.contains(QStringLiteral("password")));
        Ed3kHosterPrefs k = h;
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterAccounts"),
                                                ipc.value(QStringLiteral("ed3kHosterAccounts"))));
        QCOMPARE(k.accounts.at(0).password, QStringLiteral("s3cret"));
        // nor the upload key: only that one is set; absent keeps it, an empty one clears it
        QVERIFY(!acc.contains(QStringLiteral("uploadKey")));
        QVERIFY(acc.value(QStringLiteral("hasUploadKey")).toBool());
        QCOMPARE(k.accounts.at(0).uploadKey, QStringLiteral("upk3y"));
        {
            Ed3kHosterPrefs gui;   // the GUI's copy: knows only that a key is stored
            QVERIFY(Preferences::applyEd3kHosterKey(gui, QStringLiteral("ed3kHosterAccounts"),
                                                    ipc.value(QStringLiteral("ed3kHosterAccounts"))));
            QVERIFY(gui.accounts.at(0).uploadKey.isEmpty());
            QVERIFY(gui.accounts.at(0).hasUploadKey);
            QVERIFY(gui.accounts.at(0).chunkedUpload);
            // absent keeps the choice, false turns it off
            Ed3kHosterPrefs off = k;
            QCborMap no = acc;
            no.insert(QStringLiteral("chunkedUpload"), false);
            QVERIFY(Preferences::applyEd3kHosterKey(off, QStringLiteral("ed3kHosterAccounts"), QCborArray{no}));
            QVERIFY(!off.accounts.at(0).chunkedUpload);
            QVERIFY(k.accounts.at(0).chunkedUpload);
            Ed3kHosterPrefs cleared = k;
            QCborMap rm = acc;
            rm.insert(QStringLiteral("uploadKey"), QString());
            QVERIFY(Preferences::applyEd3kHosterKey(cleared, QStringLiteral("ed3kHosterAccounts"), QCborArray{rm}));
            QVERIFY(cleared.accounts.at(0).uploadKey.isEmpty());
            QVERIFY(!cleared.accounts.at(0).hasUploadKey);
            QCOMPARE(cleared.accounts.at(0).password, QStringLiteral("s3cret"));
        }
        // IPC never carries the session; the unchanged login keeps it, a new password drops it
        QVERIFY(!ipc.value(QStringLiteral("ed3kHosterDebrid")).toArray().at(0).toMap().contains(QStringLiteral("session")));
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterDebrid"), ipc.value(QStringLiteral("ed3kHosterDebrid"))));
        QCOMPARE(k.debrid.at(0).session, h.debrid.at(0).session);
        QCborMap typed = ipc.value(QStringLiteral("ed3kHosterDebrid")).toArray().at(0).toMap();
        typed.insert(QStringLiteral("password"), QStringLiteral("other"));
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterDebrid"), QCborArray{typed}));
        QVERIFY(k.debrid.at(0).session.isEmpty());
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterMaxStreams"), QCborValue(99)));
        QCOMPARE(k.maxStreams, uint32{16});
        QCOMPARE(Ed3kHosterPrefs{}.maxPerHoster, uint32{0});   // off: only the global limit (JD default)
        QCOMPARE(ipc.value(QStringLiteral("ed3kHosterMaxPerHoster")).toInteger(), qint64{2});
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterMaxPerHoster"), QCborValue(99)));
        QCOMPARE(k.maxPerHoster, uint32{16});
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterMaxPerHoster"), QCborValue(0)));
        QCOMPARE(k.maxPerHoster, uint32{0});
        QVERIFY(!Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kLan"), QCborValue(true)));

        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterAutoUpdate"), QCborValue(true)));
        QVERIFY(k.autoUpdate);
        QVERIFY(!ipc.contains(QStringLiteral("ed3kHosterAutoUpdateHours")));   // YAML only

        Preferences mirror;
        mirror.updateFromCbor(ipc);
        QCOMPARE(mirror.ed3kHoster().accounts.at(0).user, QStringLiteral("me"));
        QVERIFY(mirror.ed3kHoster().accounts.at(0).password.isEmpty());
    }

    void ed3kHoster_solversRoundTrip()
    {
        // captcha solver services: on with no accounts; key-only ones have no user
        QVERIFY(Preferences().ed3kHoster().solversEnabled);
        QVERIFY(Preferences().ed3kHoster().solvers.isEmpty());

        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("solvers.yaml"));
        Ed3kHosterPrefs h;
        h.solversEnabled = false;
        h.solvers = {{QStringLiteral("2captcha.com"), {}, QStringLiteral("k3y-only")},
                     {QStringLiteral("deathbycaptcha.com"), QStringLiteral("me"), QStringLiteral("dbc-pass")}};
        {
            Preferences prefs;
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        QFile raw(file);
        QVERIFY(raw.open(QIODevice::ReadOnly));
        const QByteArray text = raw.readAll();
        QVERIFY(!text.contains("k3y-only"));
        QVERIFY(!text.contains("dbc-pass"));
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.ed3kHoster() == h);

        // IPC: no keys; a row without one keeps the stored key, an empty user is fine
        const QCborMap ipc = loaded.toIpcMap();
        QCOMPARE(ipc.value(QStringLiteral("ed3kHosterSolversEnabled")).toBool(true), false);
        const QCborArray rows = ipc.value(QStringLiteral("ed3kHosterSolvers")).toArray();
        QCOMPARE(rows.size(), 2);
        QVERIFY(!rows.at(0).toMap().contains(QStringLiteral("password")));
        Ed3kHosterPrefs k = h;
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterSolvers"), rows));
        QCOMPARE(k.solvers.at(0).password, QStringLiteral("k3y-only"));
        QCOMPARE(k.solvers.at(1).password, QStringLiteral("dbc-pass"));
        // a new key typed in the GUI replaces it
        QCborArray typed = rows;
        QCborMap first = typed.at(0).toMap();
        first.insert(QStringLiteral("password"), QStringLiteral("new-key"));
        typed[0] = first;
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterSolvers"), typed));
        QCOMPARE(k.solvers.at(0).password, QStringLiteral("new-key"));
        QVERIFY(k.accounts.isEmpty());   // the hoster accounts are another list
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterSolversEnabled"), QCborValue(true)));
        QVERIFY(k.solversEnabled);
    }

    void ed3kHoster_debridRoundTrip()
    {
        // multi-hosters: on with no accounts; API-key ones have no user; never a key in clear
        QVERIFY(Preferences().ed3kHoster().debridEnabled);
        QVERIFY(Preferences().ed3kHoster().debrid.isEmpty());

        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("debrid.yaml"));
        Ed3kHosterPrefs h;
        h.debridEnabled = false;
        h.debrid = {{QStringLiteral("alldebrid.com"), {}, QStringLiteral("ad-key")},
                    {QStringLiteral("real-debrid.com"), QStringLiteral("me"), QStringLiteral("rd-pass")}};
        {
            Preferences prefs;
            prefs.setEd3kHoster(h);
            QVERIFY(prefs.saveTo(file));
        }
        QFile raw(file);
        QVERIFY(raw.open(QIODevice::ReadOnly));
        const QByteArray text = raw.readAll();
        QVERIFY(!text.contains("ad-key"));
        QVERIFY(!text.contains("rd-pass"));
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.ed3kHoster() == h);

        const QCborMap ipc = loaded.toIpcMap();
        QCOMPARE(ipc.value(QStringLiteral("ed3kHosterDebridEnabled")).toBool(true), false);
        const QCborArray rows = ipc.value(QStringLiteral("ed3kHosterDebrid")).toArray();
        QCOMPARE(rows.size(), 2);
        QVERIFY(!rows.at(1).toMap().contains(QStringLiteral("password")));
        Ed3kHosterPrefs k = h;
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterDebrid"), rows));
        QCOMPARE(k.debrid.at(0).password, QStringLiteral("ad-key"));
        QCOMPARE(k.debrid.at(1).password, QStringLiteral("rd-pass"));
        QVERIFY(k.solvers.isEmpty() && k.accounts.isEmpty());
        QVERIFY(Preferences::applyEd3kHosterKey(k, QStringLiteral("ed3kHosterDebridEnabled"), QCborValue(true)));
        QVERIFY(k.debridEnabled);
    }

    void bittorrent_clamps()
    {
        Preferences prefs;
        prefs.setBtListenPort(0);
        QCOMPARE(prefs.btListenPort(), uint16{6881});
        prefs.setBtEncryption(9);
        QCOMPARE(prefs.btEncryption(), 2);
        prefs.setBtMaxActiveDownloads(0);
        QCOMPARE(prefs.btMaxActiveDownloads(), 1);
        prefs.setBtMaxActiveSeeds(500);
        QCOMPARE(prefs.btMaxActiveSeeds(), 100);
        prefs.setBtSeedRatioPercent(-5);
        QCOMPARE(prefs.btSeedRatioPercent(), 0);
        prefs.setBtSeedTimeLimitMinutes(10'000'000);
        QCOMPARE(prefs.btSeedTimeLimitMinutes(), Preferences::kMaxBtSeedTimeLimitMinutes);
        prefs.setBtSeedMinSeeds(-1);
        QCOMPARE(prefs.btSeedMinSeeds(), 0);
        prefs.setBtSeedMinSeeds(5000);
        QCOMPARE(prefs.btSeedMinSeeds(), Preferences::kMaxBtSeedMinSeeds);

        // Hand-edited file out of range
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("bt_bad.yaml"));
        QFile seed(file);
        QVERIFY(seed.open(QIODevice::WriteOnly));
        seed.write("bittorrent:\n  listenPort: 70000\n  encryption: -1\n"
                   "  maxActiveDownloads: 1000\n  maxActiveSeeds: -3\n"
                   "  seedRatioPercent: 99999\n  seedTimeLimitMinutes: -1\n"
                   "  maxDownloadKb: -10\n");
        seed.close();
        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.btListenPort(), uint16{6881});
        QCOMPARE(loaded.btEncryption(), 0);
        QCOMPARE(loaded.btMaxActiveDownloads(), 100);
        QCOMPARE(loaded.btMaxActiveSeeds(), 0);
        QCOMPARE(loaded.btSeedRatioPercent(), Preferences::kMaxBtSeedRatioPercent);
        QCOMPARE(loaded.btSeedTimeLimitMinutes(), 0);
        QCOMPARE(loaded.btMaxDownloadKb(), uint32{0});
    }

    // display.statusMessageSecs: YAML only, 600 by default, 0 = stays, kept by a save, clamped
    void statusMessageSecs_yamlOnly()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("status_msg.yaml"));
        QCOMPARE(Preferences().statusMessageSecs(), 600);
        const std::pair<int, int> cases[] = {{30, 30}, {0, 0}, {-5, 0}, {999999, 86400}};
        for (const auto& [written, expected] : cases) {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("display:\n  statusMessageSecs: " + QByteArray::number(written) + "\n");
            f.close();
            Preferences edited;
            QVERIFY(edited.load(file));
            QVERIFY(edited.saveTo(file));
            Preferences again;
            QVERIFY(again.load(file));
            QCOMPARE(again.statusMessageSecs(), expected);
        }
    }

    // YAML only keys (#330): defaults, read, kept by a save, clamped
    void bittorrent_chokingYamlOnly()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("bt_choke.yaml"));
        const auto write = [&file](const char* yaml) {
            QFile f(file);
            return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(yaml) > 0;
        };
        QVERIFY(write("bittorrent:\n  listenPort: 6881\n"));
        Preferences defaults;
        QVERIFY(defaults.load(file));
        QCOMPARE(defaults.btSeedChokingAlgorithm(), 1);
        QCOMPARE(defaults.btMixedModeAlgorithm(), 0);
        QCOMPARE(defaults.btStopTrackerTimeoutSecs(), 2);

        QVERIFY(write("bittorrent:\n  seedChokingAlgorithm: 2\n  mixedModeAlgorithm: 1\n  stopTrackerTimeoutSecs: 7\n"));
        Preferences edited;
        QVERIFY(edited.load(file));
        QVERIFY(edited.saveTo(file));
        Preferences again;
        QVERIFY(again.load(file));
        QCOMPARE(again.btSeedChokingAlgorithm(), 2);
        QCOMPARE(again.btMixedModeAlgorithm(), 1);
        QCOMPARE(again.btStopTrackerTimeoutSecs(), 7);

        QVERIFY(write("bittorrent:\n  seedChokingAlgorithm: 9\n  mixedModeAlgorithm: -4\n  stopTrackerTimeoutSecs: 999\n"));
        Preferences bad;
        QVERIFY(bad.load(file));
        QCOMPARE(bad.btSeedChokingAlgorithm(), 2);
        QCOMPARE(bad.btMixedModeAlgorithm(), 0);
        QCOMPARE(bad.btStopTrackerTimeoutSecs(), 30);
    }

    // usenetDownloadDir: category > Usenet folder > incoming; a share root; temp refused; YAML
    void usenetDownloadDir_resolvesSharesAndPersists()
    {
        TempDir tmp;
        const QString incoming = tmp.filePath(QStringLiteral("in"));
        const QString un = tmp.filePath(QStringLiteral("usenet"));
        const QString cat = tmp.filePath(QStringLiteral("cat"));
        const QString temp = tmp.filePath(QStringLiteral("temp"));
        for (const QString& d : {incoming, un, cat, temp})
            QVERIFY(QDir().mkpath(d));
        const auto file = tmp.filePath(QStringLiteral("usenet.yaml"));
        {
            Preferences prefs;
            prefs.setIncomingDir(incoming);
            prefs.setTempDirs({temp});
            prefs.setCategories({DownloadCategory{.title = QStringLiteral("All")},
                                 DownloadCategory{.title = QStringLiteral("Cat"), .incomingPath = cat},
                                 DownloadCategory{.title = QStringLiteral("Plain")}});
            QCOMPARE(prefs.usenetDirForCategory(0), incoming);
            QVERIFY(!prefs.allIncomingDirs().contains(un));

            prefs.setUsenetDownloadDir(QStringLiteral(" %1 ").arg(un));
            QCOMPARE(prefs.usenetDownloadDir(), un);
            QCOMPARE(prefs.usenetDirForCategory(0), un);
            QCOMPARE(prefs.usenetDirForCategory(2), un);    // no folder of its own
            QCOMPARE(prefs.usenetDirForCategory(1), cat);   // own folder wins
            QCOMPARE(prefs.incomingDirForCategory(0), incoming);   // eD2K unaffected
            QVERIFY(prefs.allIncomingDirs().contains(un));   // shared like incoming
            QVERIFY(prefs.toIpcMap().contains(QStringLiteral("usenetDownloadDir")));
            QVERIFY(findPreferenceSpec(QStringLiteral("usenetDownloadDir")));
            QVERIFY(prefs.saveTo(file));

            // gone (unmounted): back to incoming
            QVERIFY(QDir(un).removeRecursively());
            QCOMPARE(prefs.usenetDirForCategory(0), incoming);
            QVERIFY(!QFileInfo::exists(un));   // not recreated

            // inside temp: refused, would never be shared
            prefs.setUsenetDownloadDir(temp + QStringLiteral("/sub"));
            QVERIFY(prefs.usenetDownloadDir().isEmpty());
        }
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QCOMPARE(loaded.usenetDownloadDir(), un);
    }

    // Schema holds REST/IPC writes to the documented ranges
    void bittorrent_schema()
    {
        // a program to run is not set over REST/MCP
        QVERIFY(!findPreferenceSpec(QStringLiteral("ed3kHosterJava"))->writable);

        const QStringList keys{
            QStringLiteral("btEnabled"), QStringLiteral("btListenPort"),
            QStringLiteral("btDownloadDir"), QStringLiteral("btMaxDownloadKb"),
            QStringLiteral("btMaxUploadKb"), QStringLiteral("btDht"), QStringLiteral("btLsd"),
            QStringLiteral("btPex"), QStringLiteral("btEncryption"),
            QStringLiteral("btMaxActiveDownloads"), QStringLiteral("btMaxActiveSeeds"),
            QStringLiteral("btSeedRatioPercent"), QStringLiteral("btSeedTimeLimitMinutes"),
            QStringLiteral("btSeedMinSeeds"), QStringLiteral("btStopAfterMetadata")};
        const QCborMap map = Preferences{}.toIpcMap();
        for (const QString& key : keys) {
            const PrefSpec* spec = findPreferenceSpec(key);
            QVERIFY2(spec, qPrintable(key));
            QVERIFY2(spec->writable, qPrintable(key));
            QVERIFY2(map.contains(key), qPrintable(key));
            QVERIFY2(preferenceProblem(*spec, map.value(key)).isEmpty(), qPrintable(key));
        }

        const auto problem = [](const char* key, const QCborValue& v) {
            return preferenceProblem(*findPreferenceSpec(QString::fromLatin1(key)), v);
        };
        QVERIFY(!problem("btListenPort", 0).isEmpty());
        QVERIFY(!problem("btListenPort", 65536).isEmpty());
        QVERIFY(problem("btListenPort", 6881).isEmpty());
        QVERIFY(!problem("btEncryption", 3).isEmpty());
        QVERIFY(!problem("btMaxActiveDownloads", 0).isEmpty());
        QVERIFY(problem("btMaxActiveSeeds", 0).isEmpty());
        QVERIFY(!problem("btSeedRatioPercent", 10001).isEmpty());
        QVERIFY(!problem("btSeedTimeLimitMinutes", 525601).isEmpty());
        QVERIFY(!problem("btSeedMinSeeds", 1001).isEmpty());
        QVERIFY(!problem("btDht", 1).isEmpty());   // must be a bool
        QVERIFY(!problem("btDownloadDir", true).isEmpty());

        // #312: Options and web API send tracker lists as arrays
        const QCborValue trackers = QCborArray::fromStringList(
            {QStringLiteral("udp://a.example:1337/announce"), QStringLiteral("https://b.example/announce")});
        for (const char* key : {"btDefaultTrackers", "btPublicTrackers", "btI2pTrackers"}) {
            QVERIFY2(problem(key, trackers).isEmpty(), key);
            QVERIFY2(problem(key, QStringLiteral("udp://a.example:1337/announce")).isEmpty(), key);
            QVERIFY2(!problem(key, QCborArray{1, 2}).isEmpty(), key);
        }
        QVERIFY(!problem("btDownloadDir", trackers).isEmpty());
    }

    // 0 = never disable a server; no Options value, but valid in the file
    void load_keepsZeroDeadServerRetries()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        QFile seed(file);
        QVERIFY(seed.open(QIODevice::WriteOnly));
        seed.write("serverConnection:\n  deadServerRetries: 0\n  globalSearchCatalogueServers: 0\n");
        seed.close();

        Preferences loaded;
        loaded.load(file);
        QCOMPARE(loaded.deadServerRetries(), uint32{0});
        QCOMPARE(loaded.globalSearchCatalogueServers(), uint32{0});   // 0 = never decline
    }

    // -- Load / Save ----------------------------------------------------------

    // #169: the periodic save queues; a later save() wins, a load() sees the queued copy
    void saveInBackground_neverBeatsALaterSave()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences p;
        p.load(file);

        p.setNick(QStringLiteral("Queued"));
        p.saveInBackground();
        {
            Preferences reader;
            reader.load(file);
            QCOMPARE(reader.nick(), QStringLiteral("Queued"));
        }

        p.setNick(QStringLiteral("Background"));
        p.saveInBackground();
        p.setNick(QStringLiteral("Direct"));
        QVERIFY(p.save());
        BackgroundFileWriter::instance().flush();

        Preferences reader;
        reader.load(file);
        QCOMPARE(reader.nick(), QStringLiteral("Direct"));
    }

    void loadSave_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        // Create prefs with non-default values
        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent.yaml"))); // get defaults + generated hash

            p1.setNick(QStringLiteral("TestUser"));
            p1.setAutoConnect(true);
            p1.setReconnect(false);
            p1.setFilterLANIPs(false);
            p1.setMaxConnections(200);
            p1.setMaxHalfConnections(15);
            p1.setMaxServedBuddies(5);
            p1.setMaxUpload(50);
            p1.setMaxDownload(100);
            p1.setMinUpload(5);
            p1.setCryptLayerSupported(false);
            p1.setCryptLayerRequested(false);
            p1.setCryptLayerRequired(true);
            p1.setCryptTCPPaddingLength(64);
            p1.setProxyType(3);
            p1.setProxyHost(QStringLiteral("proxy.example.com"));
            p1.setProxyPort(9050);
            p1.setProxyEnablePassword(true);
            p1.setProxyUser(QStringLiteral("user1"));
            p1.setProxyPassword(QStringLiteral("pass1"));
            p1.setEnableUPnP(false);
            p1.setCloseUPnPOnExit(false);
            p1.setSeparateIPv6Queue(true);    // non-default, so a lost key would show
            p1.setIpv6UsePrivacyAddress(true);
            p1.setServerPreferIPv6(false);
            // One switch per process — both must survive the round trip
            p1.setLogToDiskCore(true);
            p1.setLogToDiskGui(true);
            p1.setMaxLogFileSize(2048);
            p1.setVerbose(true);
            p1.setMaxSourcesPerFile(1000);
            p1.setUseICH(false);
            p1.setStatsSaveInterval(120);
            p1.setStatsLastReset(1700000000);
            QVERIFY(!p1.showStatusBarFreeSpace());   // #165: off by default, as qBittorrent
            p1.setShowStatusBarFreeSpace(true);
            QVERIFY(!p1.showStatusBarSessionTotals());   // #223: off by default
            p1.setShowStatusBarSessionTotals(true);
            p1.setIncomingDir(QStringLiteral("/tmp/incoming"));
            p1.setTempDirs({QStringLiteral("/tmp/t1"), QStringLiteral("/tmp/t2")});
            p1.setBindAddress(QStringLiteral("192.168.1.100"));

            QVERIFY(p1.saveTo(file));
        }

        // Load into new instance and verify
        Preferences p2;
        QVERIFY(p2.load(file));

        QCOMPARE(p2.nick(), QStringLiteral("TestUser"));
        QCOMPARE(p2.autoConnect(), true);
        QCOMPARE(p2.reconnect(), false);
        QCOMPARE(p2.filterLANIPs(), false);
        QCOMPARE(p2.maxConnections(), static_cast<uint16>(200));
        QCOMPARE(p2.maxHalfConnections(), static_cast<uint16>(15));
        QCOMPARE(p2.maxServedBuddies(), static_cast<uint16>(5));
        QCOMPARE(p2.maxUpload(), 50u);
        QCOMPARE(p2.maxDownload(), 100u);
        QCOMPARE(p2.minUpload(), 5u);
        QCOMPARE(p2.cryptLayerSupported(), false);
        QCOMPARE(p2.cryptLayerRequested(), false);
        QCOMPARE(p2.cryptLayerRequired(), true);
        QCOMPARE(p2.cryptTCPPaddingLength(), static_cast<uint8>(64));
        QCOMPARE(p2.proxyType(), 3);
        QCOMPARE(p2.proxyHost(), QStringLiteral("proxy.example.com"));
        QCOMPARE(p2.proxyPort(), static_cast<uint16>(9050));
        QCOMPARE(p2.proxyEnablePassword(), true);
        QCOMPARE(p2.proxyUser(), QStringLiteral("user1"));
        QCOMPARE(p2.proxyPassword(), QStringLiteral("pass1"));
        QCOMPARE(p2.enableUPnP(), false);
        QCOMPARE(p2.closeUPnPOnExit(), false);
        QCOMPARE(p2.separateIPv6Queue(), true);
        QCOMPARE(p2.ipv6UsePrivacyAddress(), true);
        QCOMPARE(p2.serverPreferIPv6(), false);
        QCOMPARE(p2.logToDiskCore(), true);
        QCOMPARE(p2.logToDiskGui(), true);
        QCOMPARE(p2.maxLogFileSize(), 2048u);
        QCOMPARE(p2.verbose(), true);
        QCOMPARE(p2.maxSourcesPerFile(), static_cast<uint16>(1000));
        QCOMPARE(p2.useICH(), false);
        QCOMPARE(p2.statsSaveInterval(), 120u);
        QCOMPARE(p2.statsLastReset(), uint64{1700000000});
        QCOMPARE(p2.showStatusBarFreeSpace(), true);
        QCOMPARE(p2.showStatusBarSessionTotals(), true);
        QCOMPARE(p2.incomingDir(), QStringLiteral("/tmp/incoming"));
        QCOMPARE(p2.tempDirs(), QStringList({QStringLiteral("/tmp/t1"), QStringLiteral("/tmp/t2")}));
        QCOMPARE(p2.bindAddress(), QStringLiteral("192.168.1.100"));
    }

    // -- HTTP Cache -----------------------------------------------------------

    void httpCache_defaults()
    {
        Preferences prefs;

        // Off until an operator turns it on and supplies a server: publishing
        // without a URL and key cannot work, and silently trying would be worse.
        QCOMPARE(prefs.httpCacheEnabled(), false);
        QCOMPARE(prefs.httpCacheAllowDownload(), true);
        QCOMPARE(prefs.httpCacheAllowUpload(), true);
        QVERIFY(prefs.httpCacheServers().isEmpty());
        QCOMPARE(prefs.httpCacheMinClients(), 2u);
        QCOMPARE(prefs.httpCacheMaxConcurrentFetches(), 2u);
    }

    void httpCache_clampsNonsenseValues()
    {
        Preferences prefs;

        // 1 is meaningful (single-peer testing); 0 would publish every part of
        // every shared file the moment anything was queued.
        prefs.setHttpCacheMinClients(0);
        QCOMPARE(prefs.httpCacheMinClients(), 1u);

        prefs.setHttpCacheMaxConcurrentPublishes(0);
        QCOMPARE(prefs.httpCacheMaxConcurrentPublishes(), 1u);
        prefs.setHttpCacheMaxConcurrentFetches(0);
        QCOMPARE(prefs.httpCacheMaxConcurrentFetches(), 1u);

        // A trailing slash would make every request path a double slash — and two
        // spellings of one server would each get their own list entry and their
        // own backoff.
        prefs.setHttpCacheServers({{{}, QStringLiteral("  http://localhost/cache//  "),
                                    QStringLiteral(" k "), {}, true}});
        QCOMPARE(prefs.httpCacheServers().size(), 1);
        QCOMPARE(prefs.httpCacheServers().at(0).baseUrl,
                 QStringLiteral("http://localhost/cache"));
        QCOMPARE(prefs.httpCacheServers().at(0).apiKey, QStringLiteral("k"));
    }

    /// The list is written to by hand and by a stream of configuration links, and
    /// neither is trusted to respect the invariants the rest of the code assumes.
    void httpCache_serverListIsSanitised()
    {
        Preferences prefs;

        QList<HttpCacheServerConfig> servers;
        servers.append({{}, QStringLiteral("http://a.example"), QStringLiteral("ka"), {}, true});
        servers.append({{}, QStringLiteral("   "), QStringLiteral("kb"), {}, true});
        servers.append({{}, QStringLiteral("http://a.example/"), QStringLiteral("kc"), {}, true});
        for (int i = 0; i < Preferences::kMaxHttpCacheServers + 3; ++i) {
            servers.append({{}, QStringLiteral("http://s%1.example").arg(i),
                            QStringLiteral("k%1").arg(i), {}, true});
        }
        prefs.setHttpCacheServers(servers);

        const auto stored = prefs.httpCacheServers();
        QCOMPARE(stored.size(), Preferences::kMaxHttpCacheServers);
        // The server with no URL is not a server, and the duplicate keeps the
        // first spelling's credential rather than the later one's.
        QCOMPARE(stored.at(0).baseUrl, QStringLiteral("http://a.example"));
        QCOMPARE(stored.at(0).apiKey, QStringLiteral("ka"));
        QCOMPARE(stored.at(1).baseUrl, QStringLiteral("http://s0.example"));
    }

    void httpCache_addOrUpdateAppendsThenRekeys()
    {
        Preferences prefs;
        prefs.setHttpCacheEnabled(true);
        prefs.setHttpCacheAllowUpload(true);

        const QString first = QStringLiteral("https://one.example");
        const QString second = QStringLiteral("https://two.example");

        QCOMPARE(prefs.httpCacheServerAction(first, QStringLiteral("k1")),
                 HttpCacheServerAction::Add);
        QVERIFY(prefs.addOrUpdateHttpCacheServer(
            {QStringLiteral("One"), first, QStringLiteral("k1"), QStringLiteral("default"), true}));

        // Applying the same link twice must be a no-op the caller can report
        // quietly, or the clipboard watcher raises a dialog on every copy.
        QCOMPARE(prefs.httpCacheServerAction(first, QStringLiteral("k1")),
                 HttpCacheServerAction::Unchanged);

        // A second server joins the rotation rather than replacing the first.
        QCOMPARE(prefs.httpCacheServerAction(second, QStringLiteral("k2")),
                 HttpCacheServerAction::Add);
        QVERIFY(prefs.addOrUpdateHttpCacheServer({{}, second, QStringLiteral("k2"), {}, true}));
        QCOMPARE(prefs.httpCacheServers().size(), 2);
        QCOMPARE(prefs.httpCacheServers().at(0).baseUrl, first);
        QCOMPARE(prefs.httpCacheServers().at(1).baseUrl, second);

        // Same base URL, new credential: a re-keying, in place. Moving it would
        // reshuffle the rotation for no reason.
        QCOMPARE(prefs.httpCacheServerAction(first, QStringLiteral("rotated")),
                 HttpCacheServerAction::UpdateKey);
        QVERIFY(prefs.addOrUpdateHttpCacheServer(
            {QStringLiteral("One"), first + QStringLiteral("/"), QStringLiteral("rotated"), {},
             true}));
        QCOMPARE(prefs.httpCacheServers().size(), 2);
        QCOMPARE(prefs.httpCacheServers().at(0).baseUrl, first);
        QCOMPARE(prefs.httpCacheServers().at(0).apiKey, QStringLiteral("rotated"));

        // A matching credential on a disabled entry is still worth acting on: the
        // link is how an operator switches that server back on.
        auto servers = prefs.httpCacheServers();
        servers[1].enabled = false;
        prefs.setHttpCacheServers(servers);
        QCOMPARE(prefs.httpCacheServerAction(second, QStringLiteral("k2")),
                 HttpCacheServerAction::UpdateKey);
    }

    void httpCache_serverListIsCapped()
    {
        Preferences prefs;
        prefs.setHttpCacheEnabled(true);
        prefs.setHttpCacheAllowUpload(true);

        for (int i = 0; i < Preferences::kMaxHttpCacheServers; ++i) {
            QVERIFY(prefs.addOrUpdateHttpCacheServer({{}, QStringLiteral("http://s%1.example").arg(i),
                                                      QStringLiteral("k%1").arg(i), {}, true}));
        }

        const QString extra = QStringLiteral("http://one-too-many.example");
        QCOMPARE(prefs.httpCacheServerAction(extra, QStringLiteral("k")),
                 HttpCacheServerAction::Full);
        QVERIFY(!prefs.addOrUpdateHttpCacheServer({{}, extra, QStringLiteral("k"), {}, true}));
        QCOMPARE(prefs.httpCacheServers().size(), Preferences::kMaxHttpCacheServers);

        // Full is about *new* servers. Re-keying one already in the list has to
        // keep working, or a full list would be unmaintainable.
        QCOMPARE(prefs.httpCacheServerAction(QStringLiteral("http://s0.example"),
                                             QStringLiteral("new")),
                 HttpCacheServerAction::UpdateKey);
        QVERIFY(prefs.addOrUpdateHttpCacheServer(
            {{}, QStringLiteral("http://s0.example"), QStringLiteral("new"), {}, true}));
    }

    // batch 15: ed3k:cache links hold an upload key (http-source.md §4.1): encrypted in the
    // file, never over IPC
    void ed3kCacheServers_roundTripEncrypted()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("e3c.yaml"));
        const QString key = QStringLiteral("upl0adk3y-0123456789");
        const QStringList links{QStringLiteral("ed3k:cache?url=https%3A%2F%2Fc.example&key=%1&kid=main").arg(key)};
        {
            Preferences p1;
            QVERIFY(p1.ed3kCacheServers().isEmpty());
            p1.setEd3kCacheServers(links);
            QVERIFY(p1.saveTo(file));
        }
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray raw = f.readAll();
        QVERIFY2(!raw.contains(key.toUtf8()), "cache key written in the clear");
        QVERIFY(raw.contains("cacheServersEnc"));
        Preferences p2;
        QVERIFY(p2.load(file));
        QCOMPARE(p2.ed3kCacheServers(), links);
        const QCborMap ipc = p2.toIpcMap();
        for (auto it = ipc.constBegin(); it != ipc.constEnd(); ++it)
            QVERIFY2(!it.value().toVariant().toString().contains(key), qPrintable(it.key().toString()));
    }

    void httpCache_roundTripsAndEncryptsTheApiKey()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("hc.yaml"));
        const QString secret = QStringLiteral("s3cr3t-api-key-0123456789");
        const QString secret2 = QStringLiteral("second-server-key-9876543210");

        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent.yaml")));

            p1.setHttpCacheEnabled(true);
            p1.setHttpCacheAllowDownload(false);
            p1.setHttpCacheAllowUpload(true);
            p1.setHttpCacheServers(
                {{QStringLiteral("Primary"),
                  QStringLiteral("http://localhost/emule-http-cache-php"), secret,
                  QStringLiteral("default"), true},
                 {QStringLiteral("Backup"), QStringLiteral("https://cache.example.com"), secret2,
                  QStringLiteral("backup"), false}});
            p1.setHttpCacheMinClients(3);
            p1.setHttpCacheChunkTtlSeconds(900);
            p1.setHttpCacheMaxPublishBytesPerDay(UINT64_C(104857600));
            p1.setHttpCachePublishRateKBs(512);
            p1.setHttpCacheMaxConcurrentPublishes(2);
            p1.setHttpCacheMaxConcurrentFetches(4);

            QVERIFY(p1.saveTo(file));
        }

        Preferences p2;
        QVERIFY(p2.load(file));

        QCOMPARE(p2.httpCacheEnabled(), true);
        QCOMPARE(p2.httpCacheAllowDownload(), false);
        QCOMPARE(p2.httpCacheAllowUpload(), true);
        // Order is the rotation, so it has to survive the file.
        const auto servers = p2.httpCacheServers();
        QCOMPARE(servers.size(), 2);
        QCOMPARE(servers.at(0).name, QStringLiteral("Primary"));
        QCOMPARE(servers.at(0).baseUrl,
                 QStringLiteral("http://localhost/emule-http-cache-php"));
        QCOMPARE(servers.at(0).apiKey, secret);
        QCOMPARE(servers.at(0).keyId, QStringLiteral("default"));
        QCOMPARE(servers.at(0).enabled, true);
        QCOMPARE(servers.at(1).baseUrl, QStringLiteral("https://cache.example.com"));
        QCOMPARE(servers.at(1).apiKey, secret2);
        QCOMPARE(servers.at(1).enabled, false);
        QCOMPARE(p2.httpCacheMinClients(), 3u);
        QCOMPARE(p2.httpCacheChunkTtlSeconds(), 900u);
        QCOMPARE(p2.httpCacheMaxPublishBytesPerDay(), UINT64_C(104857600));
        QCOMPARE(p2.httpCachePublishRateKBs(), 512u);
        QCOMPARE(p2.httpCacheMaxConcurrentPublishes(), 2u);
        QCOMPARE(p2.httpCacheMaxConcurrentFetches(), 4u);

        // The credential must never be readable in the file itself.
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray raw = f.readAll();
        QVERIFY2(!raw.contains(secret.toUtf8()), "API key was written in the clear");
        QVERIFY2(!raw.contains(secret2.toUtf8()), "second API key was written in the clear");
        QVERIFY(raw.contains("apiKeyEnc"));
    }

    void httpCache_acceptsAHandWrittenPlaintextKey()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("hand.yaml"));

        // What an operator actually types on first setup. It must work, and then
        // be rewritten in encrypted form.
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(
            "httpCache:\n"
            "  enabled: true\n"
            "  servers:\n"
            "    - baseUrl: \"http://localhost/emule-http-cache-php/\"\n"
            "      apiKey: \"typed-by-hand\"\n"
            "  minClients: 1\n");
        f.close();

        Preferences p;
        QVERIFY(p.load(file));
        QCOMPARE(p.httpCacheEnabled(), true);
        QCOMPARE(p.httpCacheServers().size(), 1);
        QCOMPARE(p.httpCacheServers().at(0).apiKey, QStringLiteral("typed-by-hand"));
        // Trailing slash normalised on the way in, not just via the setter.
        QCOMPARE(p.httpCacheServers().at(0).baseUrl,
                 QStringLiteral("http://localhost/emule-http-cache-php"));
        // Absent `enabled:` means yes: a hand-written entry nobody switched off.
        QCOMPARE(p.httpCacheServers().at(0).enabled, true);
        QCOMPARE(p.httpCacheMinClients(), 1u);

        const auto file2 = tmp.filePath(QStringLiteral("hand2.yaml"));
        QVERIFY(p.saveTo(file2));

        QFile g(file2);
        QVERIFY(g.open(QIODevice::ReadOnly));
        const QByteArray raw = g.readAll();
        QVERIFY2(!raw.contains("typed-by-hand"), "plaintext key survived the save");
    }

    void httpCache_partialSectionKeepsDefaults()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("partial.yaml"));

        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("httpCache:\n  enabled: true\n");
        f.close();

        Preferences p;
        QVERIFY(p.load(file));
        QCOMPARE(p.httpCacheEnabled(), true);
        // Everything unmentioned must still be its compiled-in default — the
        // section is hand-edited, so a partial block has to be valid.
        QCOMPARE(p.httpCacheMinClients(), 2u);
        QCOMPARE(p.httpCacheChunkTtlSeconds(), 21600u);
        QCOMPARE(p.httpCacheAllowDownload(), true);
    }

    void load_missingFile()
    {
        TempDir tmp;
        Preferences prefs;
        // Non-existent file → defaults applied, returns true (first run)
        QVERIFY(prefs.load(tmp.filePath(QStringLiteral("does_not_exist.yaml"))));
        QCOMPARE(prefs.nick(), QStringLiteral("https://emule-qt.org"));
        QCOMPARE(prefs.maxConnections(), static_cast<uint16>(500));
        // User hash should be generated
        auto hash = prefs.userHash();
        QVERIFY(!isnulmd4(hash.data()));
    }

    void load_malformedYaml()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("bad.yaml"));

        // Write malformed YAML
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("general:\n  nick: [unterminated\n  bad:: yaml::: {\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(!prefs.load(file));
        // Should fall back to defaults
        QCOMPARE(prefs.nick(), QStringLiteral("https://emule-qt.org"));
    }

    void load_partialYaml()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("partial.yaml"));

        // Write only general.nick
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("general:\n  nick: \"CustomNick\"\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.nick(), QStringLiteral("CustomNick"));
        // Everything else should be defaults
        QCOMPARE(prefs.maxConnections(), static_cast<uint16>(500));
        QCOMPARE(prefs.cryptLayerSupported(), true);
        QCOMPARE(prefs.enableUPnP(), true);
    }

    // -- Update URLs ----------------------------------------------------------

    void updateUrls_defaults()
    {
        Preferences prefs;
        QCOMPARE(prefs.serverListURLs(), Preferences::defaultServerListURLs());
        QCOMPARE(prefs.serverListURLs().size(), 2);
        QCOMPARE(prefs.nodesDatURL(), QString(Preferences::kDefaultNodesDatURL));
        QCOMPARE(prefs.ipFilterUpdateUrl(), QString(Preferences::kDefaultIpFilterUpdateUrl));
    }

    void updateUrls_emptyFallsBackToDefault()
    {
        Preferences prefs;
        prefs.setServerListURLs({QStringLiteral("  https://example.org/server.met "), QString(),
                                 QStringLiteral("https://example.org/server.met")});
        prefs.setNodesDatURL(QStringLiteral("https://example.org/nodes.dat"));
        prefs.setIpFilterUpdateUrl(QStringLiteral(" https://example.org/ipfilter.zip "));
        QCOMPARE(prefs.serverListURLs(), QStringList{QStringLiteral("https://example.org/server.met")});
        QCOMPARE(prefs.nodesDatURL(), QStringLiteral("https://example.org/nodes.dat"));
        QCOMPARE(prefs.ipFilterUpdateUrl(), QStringLiteral("https://example.org/ipfilter.zip"));

        prefs.setServerListURLs({QStringLiteral("  ")});
        prefs.setNodesDatURL(QStringLiteral("   "));
        prefs.setIpFilterUpdateUrl(QString());
        QCOMPARE(prefs.serverListURLs(), Preferences::defaultServerListURLs());
        QCOMPARE(prefs.nodesDatURL(), QString(Preferences::kDefaultNodesDatURL));
        QCOMPARE(prefs.ipFilterUpdateUrl(), QString(Preferences::kDefaultIpFilterUpdateUrl));
    }

    void ipFilterUpdateUrl_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("ipfilter_url.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("security:\n  ipFilterUpdateUrl: \"\"\n");
            f.close();
        }
        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.ipFilterUpdateUrl(), QString(Preferences::kDefaultIpFilterUpdateUrl));

        prefs.setIpFilterUpdateUrl(QStringLiteral("https://example.org/ipfilter.zip"));
        QVERIFY(prefs.save());
        Preferences reloaded;
        QVERIFY(reloaded.load(file));
        QCOMPARE(reloaded.ipFilterUpdateUrl(), QStringLiteral("https://example.org/ipfilter.zip"));

        // An older daemon's map has no value; it must not blank the field.
        QCborMap map = reloaded.toIpcMap();
        map.insert(QStringLiteral("ipFilterUpdateUrl"), QString());
        Preferences gui;
        gui.updateFromCbor(map);
        QCOMPARE(gui.ipFilterUpdateUrl(), QString(Preferences::kDefaultIpFilterUpdateUrl));
    }

    void updateUrls_yamlRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("urls.yaml"));
        {
            Preferences prefs;
            QVERIFY(prefs.load(file));
            prefs.setServerListURLs({QStringLiteral("https://example.org/server.met"),
                                     QStringLiteral("http://example.net/server.met")});
            prefs.setNodesDatURL(QStringLiteral("https://example.org/nodes.dat"));
            QVERIFY(prefs.save());
        }
        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.serverListURLs(), (QStringList{QStringLiteral("https://example.org/server.met"),
                                                      QStringLiteral("http://example.net/server.met")}));
        QCOMPARE(prefs.nodesDatURL(), QStringLiteral("https://example.org/nodes.dat"));
    }

    void updateUrls_emptyYamlValueLoadsDefault()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("empty_urls.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("serverConnection:\n  serverListURL: \"\"\nkademlia:\n  nodesDatURL: \"\"\n");
            f.close();
        }
        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.serverListURLs(), Preferences::defaultServerListURLs());
        QCOMPARE(prefs.nodesDatURL(), QString(Preferences::kDefaultNodesDatURL));
    }

    void serverListURLs_oldSingleKeyMigrates()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("old_url.yaml"));
        const auto write = [&](const QByteArray& url) {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("serverConnection:\n  serverListURL: \"" + url + "\"\n");
        };
        // the old default was saved in every profile: follows the new list
        write("https://upd.emule-security.org/server.met");
        {
            Preferences prefs;
            QVERIFY(prefs.load(file));
            QCOMPARE(prefs.serverListURLs(), Preferences::defaultServerListURLs());
        }
        // a custom one stays the only URL
        write("https://example.org/server.met");
        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.serverListURLs(), QStringList{QStringLiteral("https://example.org/server.met")});
    }

    void updateUrls_ipcMapRoundTrip()
    {
        Preferences daemon;
        daemon.setServerListURLs({QStringLiteral("https://example.org/server.met"),
                                  QStringLiteral("http://example.net/server.met")});
        daemon.setNodesDatURL(QStringLiteral("https://example.org/nodes.dat"));
        QCborMap map = daemon.toIpcMap();

        Preferences gui;
        gui.updateFromCbor(map);
        QCOMPARE(gui.serverListURLs(), (QStringList{QStringLiteral("https://example.org/server.met"),
                                                    QStringLiteral("http://example.net/server.met")}));
        QCOMPARE(gui.nodesDatURL(), QStringLiteral("https://example.org/nodes.dat"));

        // An older daemon's map has no nodes.dat key; an empty one must not stick either.
        map.remove(QStringLiteral("nodesDatURL"));
        map.insert(QStringLiteral("serverListURLs"), QString());
        gui.updateFromCbor(map);
        QCOMPARE(gui.serverListURLs(), Preferences::defaultServerListURLs());
        QCOMPARE(gui.nodesDatURL(), QString(Preferences::kDefaultNodesDatURL));
    }

    // -- Validation -----------------------------------------------------------

    void validate_nickTruncation()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("longNick.yaml"));

        // Write a 100-char nick
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QString longNick(100, QLatin1Char('A'));
            f.write(QStringLiteral("general:\n  nick: \"%1\"\n").arg(longNick).toUtf8());
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.nick().size(), 50);
    }

    void validate_minUploadClamped()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("v.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("bandwidth:\n  minUpload: 0\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.minUpload(), 1u);
    }

    void validate_cryptPaddingClamped()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("v.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("encryption:\n  cryptTCPPaddingLength: 255\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.cryptTCPPaddingLength(), static_cast<uint8>(254));
    }

    void validate_proxyTypeClamped()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("v.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("proxy:\n  type: 99\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.proxyType(), 0);
    }

    void validate_maxSourcesClamped()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("v.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("files:\n  maxSourcesPerFile: 99999\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.maxSourcesPerFile(), static_cast<uint16>(5000));
    }

    // -- Factory methods ------------------------------------------------------

    void factory_obfuscationConfig()
    {
        Preferences prefs;
        prefs.setCryptLayerSupported(true);
        prefs.setCryptLayerRequired(true);
        prefs.setCryptTCPPaddingLength(200);
        auto hash = Preferences::generateUserHash();
        prefs.setUserHash(hash);

        auto cfg = prefs.obfuscationConfig();
        QCOMPARE(cfg.cryptLayerEnabled, true);
        QCOMPARE(cfg.cryptLayerRequired, true);
        // Strict is an independent hidden option (MFC CryptLayerRequiredStrict), default false —
        // requiring encryption alone must NOT imply strict (that would reject server test callbacks).
        QCOMPARE(cfg.cryptLayerRequiredStrict, false);
        QCOMPARE(cfg.userHash, hash);
        QCOMPARE(cfg.cryptTCPPaddingLength, static_cast<uint8>(200));

        // over IPC; 255 would be a modulo by zero in a uint8
        Preferences gui;
        gui.updateFromCbor(prefs.toIpcMap());
        QCOMPARE(gui.cryptTCPPaddingLength(), static_cast<uint8>(200));
        prefs.setCryptTCPPaddingLength(255);
        QCOMPARE(prefs.cryptTCPPaddingLength(), static_cast<uint8>(254));

        // Strict propagates only when explicitly set.
        prefs.setCryptLayerRequiredStrict(true);
        QCOMPARE(prefs.obfuscationConfig().cryptLayerRequiredStrict, true);
    }

    void factory_proxySettings()
    {
        Preferences prefs;
        prefs.setProxyType(3);
        prefs.setProxyHost(QStringLiteral("socks.example.com"));
        prefs.setProxyPort(1080);
        prefs.setProxyEnablePassword(true);
        prefs.setProxyUser(QStringLiteral("u"));
        prefs.setProxyPassword(QStringLiteral("p"));

        auto ps = prefs.proxySettings();
        QCOMPARE(ps.useProxy, true);
        QCOMPARE(ps.type, 3);
        QCOMPARE(ps.host, QStringLiteral("socks.example.com"));
        QCOMPARE(ps.port, static_cast<uint16>(1080));
        QCOMPARE(ps.enablePassword, true);
        QCOMPARE(ps.user, QStringLiteral("u"));
        QCOMPARE(ps.password, QStringLiteral("p"));
    }

    void factory_proxySettings_noProxy()
    {
        Preferences prefs;
        auto ps = prefs.proxySettings();
        QCOMPARE(ps.useProxy, false);
        QCOMPARE(ps.type, 0);
    }

    // -- Static utilities -----------------------------------------------------

    // C93: a random port is one nothing listens on (MFC Preferences.cpp:2756-2797).
    void randomPort_skipsBusyPorts()
    {
        int asked = 0;
        uint16 third = 0;
        const uint16 port = Preferences::randomPort([&](uint16 candidate) {
            if (++asked < 3)
                return false;
            third = candidate;
            return true;
        });
        QCOMPARE(asked, 3);
        QCOMPARE(port, third);
        QVERIFY(port >= 4096 && port <= 65095);

        // nothing free: gives up with some port instead of looping
        asked = 0;
        (void)Preferences::randomPort([&](uint16) { ++asked; return false; });
        QCOMPARE(asked, 50);

        // the real probes hand out a port that can be bound
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::Any, Preferences::randomTCPPort()));
        QUdpSocket socket;
        QVERIFY(socket.bind(QHostAddress::Any, Preferences::randomUDPPort()));
    }

    // G79: the one "use TLS" switch became MFC's three modes. An old file keeps
    // working: implicit SSL on 465, STARTTLS elsewhere.
    void load_smtpTlsSwitchBecomesAMode()
    {
        eMule::testing::TempDir tmp;
        const auto load = [&](const QString& name, const QByteArray& yaml) {
            const QString path = tmp.filePath(name);
            QFile file(path);
            if (file.open(QIODevice::WriteOnly))
                file.write(yaml);
            file.close();
            auto prefs = std::make_unique<Preferences>();
            prefs->load(path);
            return prefs;
        };
        QCOMPARE(load(QStringLiteral("a.yml"),
                      "notifications:\n  emailSmtpPort: 465\n  emailSmtpTls: true\n")->notifyEmailSmtpSecurity(), 1);
        QCOMPARE(load(QStringLiteral("b.yml"),
                      "notifications:\n  emailSmtpPort: 587\n  emailSmtpTls: true\n")->notifyEmailSmtpSecurity(), 2);
        QCOMPARE(load(QStringLiteral("c.yml"),
                      "notifications:\n  emailSmtpPort: 25\n  emailSmtpTls: false\n")->notifyEmailSmtpSecurity(), 0);
        // the new key wins, and survives a save
        const auto modern = load(QStringLiteral("d.yml"),
                                 "notifications:\n  emailSmtpPort: 2525\n  emailSmtpSecurity: 1\n  emailSmtpTls: false\n");
        QCOMPARE(modern->notifyEmailSmtpSecurity(), 1);
        const QString saved = tmp.filePath(QStringLiteral("saved.yml"));
        QVERIFY(modern->saveTo(saved));
        Preferences again;
        QVERIFY(again.load(saved));
        QCOMPARE(again.notifyEmailSmtpSecurity(), 1);
    }

    // C92: a saved UDP port of 0 is "UDP off" and survives a load; only a file
    // without the key gets a random port (MFC Preferences.cpp:1957-1959).
    void load_udpPortZeroStaysOff()
    {
        eMule::testing::TempDir tmp;
        const auto write = [&](const QString& name, const QByteArray& yaml) {
            const QString path = tmp.filePath(name);
            QFile file(path);
            if (file.open(QIODevice::WriteOnly))
                file.write(yaml);
            return path;
        };

        Preferences off;
        QVERIFY(off.load(write(QStringLiteral("off.yml"), "network:\n  port: 5000\n  udpPort: 0\n")));
        QCOMPARE(off.udpPort(), uint16{0});
        off.setKadEnabled(true);
        QVERIFY(!off.kadUsable());

        Preferences missing;
        QVERIFY(missing.load(write(QStringLiteral("missing.yml"), "network:\n  port: 5000\n")));
        QVERIFY(missing.udpPort() != 0);
        missing.setKadEnabled(true);
        QVERIFY(missing.kadUsable());

        // and it is still 0 after a save / load round
        const QString saved = tmp.filePath(QStringLiteral("saved.yml"));
        QVERIFY(off.saveTo(saved));
        Preferences again;
        QVERIFY(again.load(saved));
        QCOMPARE(again.udpPort(), uint16{0});
    }

    // C103: a limit above the line's capacity becomes 4/5 (upload) or 9/10
    // (download) of it, as MFC Preferences.cpp:1931-1937.
    void load_limitAboveCapacityIsPulledIn()
    {
        eMule::testing::TempDir tmp;
        const QString path = tmp.filePath(QStringLiteral("limits.yml"));
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("bandwidth:\n  maxUpload: 900\n  maxDownload: 9000\n"
                       "  maxGraphUploadRate: 500\n  maxGraphDownloadRate: 1000\n");
        }
        Preferences prefs;
        QVERIFY(prefs.load(path));
        QCOMPARE(prefs.maxUpload(), uint32{400});
        QCOMPARE(prefs.maxDownload(), uint32{900});
    }

    // C79 / C87 / C103: defaults that differ from MFC on purpose (decision
    // 2026-10-09). Changing one is a decision, not a clean-up.
    void defaults_deliberatelyNotMfc()
    {
        Preferences prefs;
        QCOMPARE(prefs.deadServerRetries(), uint32{20});     // MFC 1
        QCOMPARE(prefs.globalSearchCatalogueServers(), uint32{1});   // eNode only, YAML only
        QCOMPARE(prefs.addServersFromServer(), true);        // MFC off
        QCOMPARE(prefs.safeServerConnect(), true);           // MFC off
        QCOMPARE(prefs.autoConnect(), true);                 // MFC off
        QCOMPARE(prefs.msgSecure(), false);                  // MFC on, other meaning
        QCOMPARE(prefs.checkDiskspace(), true);              // MFC off
        QCOMPARE(prefs.verbose(), true);                     // MFC off
        QCOMPARE(prefs.showExtControls(), false);
        QCOMPARE(prefs.versionCheckDays(), 2);               // MFC 5
        QCOMPARE(prefs.versionCheckEnabled(), true);
        QCOMPARE(prefs.newerPeersNotice(), true);            // YAML only
        QCOMPARE(prefs.enableUPnP(), true);                  // MFC off
        QCOMPARE(prefs.notifyEmailSmtpPort(), uint16{25});   // MFC 0
        QCOMPARE(prefs.viewSharedFilesAccess(), 1);          // friends; MFC nobody
    }

    // C102: the log options count only with verbose logging on (MFC's getters).
    void logOptions_needVerbose()
    {
        Preferences prefs;
        prefs.setLogA4AF(true);
        prefs.setLogFileSaving(true);
        prefs.setLogSourceExchange(true);
        prefs.setLogRatingDescReceived(true);
        prefs.setVerbose(false);
        QVERIFY(!prefs.wantsA4AFLog() && !prefs.wantsFileSavingLog()
                && !prefs.wantsSourceExchangeLog() && !prefs.wantsRatingDescLog());
        prefs.setVerbose(true);
        QVERIFY(prefs.wantsA4AFLog() && prefs.wantsFileSavingLog()
                && prefs.wantsSourceExchangeLog() && prefs.wantsRatingDescLog());
        prefs.setLogA4AF(false);
        QVERIFY(!prefs.wantsA4AFLog());
    }

    // Off by default: nothing is counted then. Survives YAML and the GUI mirror
    void logMemoryUsage_offByDefaultAndKept()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));
        Preferences prefs;
        prefs.setVerbose(true);
        QVERIFY(!prefs.logMemoryUsage() && !prefs.wantsMemoryLog());
        prefs.setLogMemoryUsage(true);
        QVERIFY(prefs.wantsMemoryLog());
        prefs.setVerbose(false);
        QVERIFY(!prefs.wantsMemoryLog());
        QVERIFY(prefs.saveTo(file));
        Preferences loaded;
        QVERIFY(loaded.load(file));
        QVERIFY(loaded.logMemoryUsage());
        Preferences mirror;
        mirror.updateFromCbor(prefs.toIpcMap());
        QVERIFY(mirror.logMemoryUsage());
    }

    // Off by default (downloads only); survives YAML and the GUI mirror
    void logFakeCheckShared_roundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("prefs.yaml"));

        Preferences prefs;
        QVERIFY(!prefs.logFakeCheckShared());
        prefs.setLogFakeCheckShared(true);
        QVERIFY(prefs.saveTo(file));

        Preferences loaded;
        loaded.load(file);
        QVERIFY(loaded.logFakeCheckShared());

        Preferences mirror;
        mirror.updateFromCbor(loaded.toIpcMap());
        QVERIFY(mirror.logFakeCheckShared());
    }

    void randomPort_inRange()
    {
        for (int i = 0; i < 100; ++i) {
            auto p = Preferences::randomTCPPort();
            QVERIFY2(p >= 4096 && p <= 65095,
                      qPrintable(QStringLiteral("Port %1 out of range").arg(p)));
        }
    }

    void generateUserHash_markers()
    {
        auto hash = Preferences::generateUserHash();
        QCOMPARE(hash[5], static_cast<uint8>(14));
        QCOMPARE(hash[14], static_cast<uint8>(111));
    }

    // The public user hash must not share a generator stream with the secrets: the
    // hash goes to every peer, and a replayable stream would lead to the API key.
    void secrets_doNotComeFromTheSharedEngine()
    {
        randomEngine().seed(1234);
        const std::mt19937 before = randomEngine();

        const auto hashA = Preferences::generateUserHash();
        const QString keyA = Preferences::generateApiKey();
        QVERIFY(randomEngine() == before);   // nothing drawn from it

        randomEngine().seed(1234);
        const auto hashB = Preferences::generateUserHash();
        const QString keyB = Preferences::generateApiKey();
        QVERIFY(hashA != hashB);
        QVERIFY(keyA != keyB);
        QCOMPARE(keyA.size(), 32);
    }

    void userHash_hexRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("hash_rt.yaml"));

        auto origHash = Preferences::generateUserHash();

        {
            Preferences p1;
            p1.setUserHash(origHash);
            QVERIFY(p1.saveTo(file));
        }

        Preferences p2;
        QVERIFY(p2.load(file));
        QCOMPARE(p2.userHash(), origHash);
    }

    // -- Kademlia section -----------------------------------------------------

    void kadEnabled_defaultTrue()
    {
        Preferences prefs;
        QCOMPARE(prefs.kadEnabled(), true);
    }

    void kadUDPKey_generatedOnFirstRun()
    {
        TempDir tmp;
        Preferences prefs;
        prefs.load(tmp.filePath(QStringLiteral("nonexistent_kad.yaml")));
        // After loading a non-existent file, kadUDPKey should be generated (non-zero)
        QVERIFY(prefs.kadUDPKey() != 0);
    }

    // the bundled I2P router's port is picked on the first run too, and kept
    void i2pRouterPort_pickedOnFirstRun()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("nonexistent_i2p.yaml"));
        quint16 picked = 0;
        {
            Preferences prefs;
            prefs.load(file);
            picked = prefs.btI2pRouterPort();
            QVERIFY(picked >= Preferences::kBtI2pRouterPortMin && picked <= Preferences::kBtI2pRouterPortMax);
        }
        Preferences again;
        again.load(file);
        QCOMPARE(again.btI2pRouterPort(), picked);
    }

    void kademlia_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("kad_rt.yaml"));

        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent_for_init.yaml")));
            p1.setKadEnabled(false);
            p1.setKadUDPKey(12345);
            QVERIFY(p1.saveTo(file));
        }

        Preferences p2;
        QVERIFY(p2.load(file));
        QCOMPARE(p2.kadEnabled(), false);
        QCOMPARE(p2.kadUDPKey(), uint32{12345});
    }

    // -- New core settings defaults -------------------------------------------

    void defaults_connection()
    {
        Preferences prefs;
        QCOMPARE(prefs.maxConsPerFive(), static_cast<uint16>(40)); // eMule 2026 bandwidth default
    }

    void defaults_serverExtended()
    {
        Preferences prefs;
        QCOMPARE(prefs.addServersFromClients(), false);   // MFC default
        QCOMPARE(prefs.filterServerByIP(), false);
    }

    void defaults_networkModes()
    {
        Preferences prefs;
        QCOMPARE(prefs.networkED2K(), true);   // fresh install: every network on
    }

    void defaults_chat()
    {
        Preferences prefs;
        QCOMPARE(prefs.msgOnlyFriends(), false);
        QCOMPARE(prefs.msgSecure(), false);
        QCOMPARE(prefs.useChatCaptchas(), true);
        QCOMPARE(prefs.enableSpamFilter(), true);
    }

    void defaults_securityExtended()
    {
        Preferences prefs;
        QCOMPARE(prefs.useSecureIdent(), true);
    }

    void defaults_downloadBehavior()
    {
        Preferences prefs;
        QCOMPARE(prefs.autoDownloadPriority(), true);
        QCOMPARE(prefs.addNewFilesPaused(), false);
    }

    void defaults_diskSpace()
    {
        Preferences prefs;
        QCOMPARE(prefs.checkDiskspace(), true);
        QCOMPARE(prefs.minFreeDiskSpace(), uint64{20971520}); // 20 MB
    }

    void defaults_search()
    {
        Preferences prefs;
        QCOMPARE(prefs.enableSearchResultFilter(), true);
    }

    // publicIP is no longer a preference — it moved to AppContext as session
    // state that must be re-derived each run. Covered by tst_AppContext.

    // -- New core settings round-trip -----------------------------------------

    void newSettings_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("new_prefs_rt.yaml"));

        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent_new.yaml")));

            p1.setMaxConsPerFive(30);
            p1.setAddServersFromClients(false);
            p1.setFilterServerByIP(true);
            p1.setNetworkED2K(false);
            p1.setMsgOnlyFriends(true);
            p1.setMsgSecure(true);
            p1.setUseChatCaptchas(true);
            p1.setEnableSpamFilter(true);
            p1.setUseSecureIdent(false);
            p1.setAutoDownloadPriority(false);
            p1.setAddNewFilesPaused(true);
            p1.setCheckDiskspace(false);
            p1.setMinFreeDiskSpace(104857600); // 100 MB
            p1.setEnableSearchResultFilter(false);

            QVERIFY(p1.saveTo(file));
        }

        Preferences p2;
        QVERIFY(p2.load(file));

        QCOMPARE(p2.maxConsPerFive(), static_cast<uint16>(30));
        QCOMPARE(p2.addServersFromClients(), false);
        QCOMPARE(p2.filterServerByIP(), true);
        QCOMPARE(p2.networkED2K(), false);
        QCOMPARE(p2.msgOnlyFriends(), true);
        QCOMPARE(p2.msgSecure(), true);
        QCOMPARE(p2.useChatCaptchas(), true);
        QCOMPARE(p2.enableSpamFilter(), true);
        QCOMPARE(p2.useSecureIdent(), false);
        QCOMPARE(p2.autoDownloadPriority(), false);
        QCOMPARE(p2.addNewFilesPaused(), true);
        QCOMPARE(p2.checkDiskspace(), false);
        QCOMPARE(p2.minFreeDiskSpace(), uint64{104857600});
        QCOMPARE(p2.enableSearchResultFilter(), false);
    }

    // Issue #9: how much of the time hashing may keep a disk busy
    void hashingDiskLoad_defaultsClampsAndRoundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("hashload.yaml"));

        Preferences p1;
        p1.load(tmp.filePath(QStringLiteral("nonexistent_hashload.yaml")));
        QCOMPARE(p1.hashingDiskLoad(), 80);
        p1.setHashingDiskLoad(5);
        QCOMPARE(p1.hashingDiskLoad(), 10);
        p1.setHashingDiskLoad(250);
        QCOMPARE(p1.hashingDiskLoad(), 100);
        p1.setHashingDiskLoad(55);
        QVERIFY(p1.saveTo(file));

        Preferences p2;
        QVERIFY(p2.load(file));
        QCOMPARE(p2.hashingDiskLoad(), 55);
    }

    void upgradeSharedFiles_isOnAndRoundTrips()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("upgrade.yaml"));
        Preferences p1;
        p1.load(tmp.filePath(QStringLiteral("nonexistent_upgrade.yaml")));
        QVERIFY(p1.upgradeSharedFiles());
        p1.setUpgradeSharedFiles(false);
        QVERIFY(p1.saveTo(file));
        Preferences p2;
        QVERIFY(p2.load(file));
        QVERIFY(!p2.upgradeSharedFiles());
    }

    // YAML-only: no IPC key, so it has to survive the file on its own
    void webServerCorsAllowedOrigins_roundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("cors_rt.yaml"));
        const QStringList origins{QStringLiteral("https://app.example.com"),
                                  QStringLiteral("http://localhost:5173")};
        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent_cors.yaml")));
            QVERIFY(p1.webServerCorsAllowedOrigins().isEmpty());  // CORS off by default
            p1.setWebServerCorsAllowedOrigins(origins);
            QVERIFY(p1.saveTo(file));
        }

        Preferences p2;
        QVERIFY(p2.load(file));
        QCOMPARE(p2.webServerCorsAllowedOrigins(), origins);
    }

    // the Options check box: one entry of the origin list, the others stay
    void webServerWebsitePlayground_keepsOtherOrigins()
    {
        TempDir tmp;
        Preferences p;
        p.load(tmp.filePath(QStringLiteral("nonexistent_playground.yaml")));
        QVERIFY(!p.webServerWebsitePlayground());
        const QStringList other{QStringLiteral("http://localhost:5173")};
        p.setWebServerCorsAllowedOrigins(other);
        p.setWebServerWebsitePlayground(true);
        p.setWebServerWebsitePlayground(true);
        QCOMPARE(p.webServerCorsAllowedOrigins(), other + QStringList{QStringLiteral("https://emule-qt.org")});
        QVERIFY(p.webServerWebsitePlayground());
        p.setWebServerWebsitePlayground(false);
        QCOMPARE(p.webServerCorsAllowedOrigins(), other);
        // typed by hand
        p.setWebServerCorsAllowedOrigins({QStringLiteral("HTTPS://eMule-Qt.org/")});
        QVERIFY(p.webServerWebsitePlayground());
        p.setWebServerWebsitePlayground(false);
        QVERIFY(p.webServerCorsAllowedOrigins().isEmpty());
    }

    // eMule's CTCP extensions on IRC; defaults as MFC (srchybrid/Preferences.cpp:2083-2093)
    void ircEmuleProto_defaultsAndRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("irc_proto.yaml"));
        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent_irc.yaml")));
            QVERIFY(p1.ircAcceptLinks());
            QVERIFY(p1.ircAcceptLinksFriendsOnly());
            QVERIFY(p1.ircAllowEmuleAddFriend());
            QVERIFY(!p1.ircIgnoreEmuleAddFriendMsgs());
            QVERIFY(!p1.ircIgnoreEmuleSendLinkMsgs());
            p1.setIrcAcceptLinks(false);
            p1.setIrcAcceptLinksFriendsOnly(false);
            p1.setIrcAllowEmuleAddFriend(false);
            p1.setIrcIgnoreEmuleAddFriendMsgs(true);
            p1.setIrcIgnoreEmuleSendLinkMsgs(true);
            QVERIFY(p1.saveTo(file));
        }

        Preferences p2;
        QVERIFY(p2.load(file));
        QVERIFY(!p2.ircAcceptLinks());
        QVERIFY(!p2.ircAcceptLinksFriendsOnly());
        QVERIFY(!p2.ircAllowEmuleAddFriend());
        QVERIFY(p2.ircIgnoreEmuleAddFriendMsgs());
        QVERIFY(p2.ircIgnoreEmuleSendLinkMsgs());
    }

    void skippedShareExtensions_defaultsNormalizeAndRoundTrip()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("skip_ext.yaml"));
        {
            Preferences p1;
            p1.load(tmp.filePath(QStringLiteral("nonexistent_skip.yaml")));
            QVERIFY(p1.skippedShareExtensions().contains(QStringLiteral(".dctmp")));
            QVERIFY(p1.skippedShareExtensions().contains(QStringLiteral("@eadir/")));
            // lowered, no dot added (#335), folders end in '/', blanks and repeats dropped
            p1.setSkippedShareExtensions({QStringLiteral(" DcTmp "), QStringLiteral(".dctmp"), {},
                                          QStringLiteral("."), QStringLiteral(".!ut"),
                                          QStringLiteral("@eaDir//"), QStringLiteral("@eadir\\"),
                                          QStringLiteral("/"), QStringLiteral("a/b/")});
            const QStringList want{QStringLiteral("dctmp"), QStringLiteral(".dctmp"),
                                   QStringLiteral(".!ut"), QStringLiteral("@eadir/")};
            QCOMPARE(p1.skippedShareExtensions(), want);
            QVERIFY(p1.saveTo(file));
        }
        Preferences p2;
        QVERIFY(p2.load(file));
        const QStringList want{QStringLiteral("dctmp"), QStringLiteral(".dctmp"),
                               QStringLiteral(".!ut"), QStringLiteral("@eadir/")};
        QCOMPARE(p2.skippedShareExtensions(), want);

        // an emptied list stays empty, no defaults back
        p2.setSkippedShareExtensions({});
        QVERIFY(p2.saveTo(file));
        Preferences p3;
        QVERIFY(p3.load(file));
        QVERIFY(p3.skippedShareExtensions().isEmpty());

        const QStringList exts{QStringLiteral(".dctmp")};
        QVERIFY(Preferences::hasSkippedExtension(QStringLiteral("Movie.mkv.DCTMP"), exts));
        QVERIFY(!Preferences::hasSkippedExtension(QStringLiteral("dctmp.mkv"), exts));
        QVERIFY(!Preferences::hasSkippedExtension(QStringLiteral("dctmp"), exts));

        // whole-name entries
        const QStringList names{QStringLiteral(".thumbs.db"), QStringLiteral(".ds_store")};
        QVERIFY(Preferences::hasSkippedExtension(QStringLiteral("Thumbs.db"), names));
        QVERIFY(Preferences::hasSkippedExtension(QStringLiteral(".DS_Store"), names));
        QVERIFY(!Preferences::hasSkippedExtension(QStringLiteral("mythumbs.db"), names));
        QVERIFY(!Preferences::hasSkippedExtension(QStringLiteral("music.db"), names));
        QVERIFY(Preferences::defaultSkippedShareExtensions().contains(QStringLiteral(".desktop.ini")));

        // no-dot entry: any name ending so, the whole name too (#335)
        const QStringList bare{QStringLiteral("synoindex_media_info"), QStringLiteral("@eadir/")};
        QVERIFY(Preferences::hasSkippedExtension(QStringLiteral("SYNOINDEX_MEDIA_INFO"), bare));
        QVERIFY(Preferences::hasSkippedExtension(QStringLiteral("x.synoindex_media_info"), bare));
        QVERIFY(!Preferences::hasSkippedExtension(QStringLiteral("@eaDir"), bare));   // folder entry
        QVERIFY(Preferences::isSkippedFolder(u"@EADIR", bare));
        QVERIFY(!Preferences::isSkippedFolder(u"synoindex_media_info", bare));
        QVERIFY(Preferences::inSkippedFolder(QStringLiteral("/vol1/share/@eaDir/movie.mkv"), bare));
        QVERIFY(!Preferences::inSkippedFolder(QStringLiteral("/vol1/share/eaDir"), bare));
        QVERIFY(!Preferences::inSkippedFolder(QStringLiteral("/vol1/@eaDir"), {QStringLiteral(".dctmp")}));
    }

    void skippedShareExtensions_oldListGetsFolderDefaultsOnce()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("skip_old.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("files:\n  skippedShareExtensions: [.dctmp]\n");
        }
        Preferences p1;
        QVERIFY(p1.load(file));
        QCOMPARE(p1.skippedShareExtensions(),
                 QStringList{QStringLiteral(".dctmp")} + Preferences::defaultSkippedShareFolders()
                     + Preferences::defaultSkippedSecrets());
        // removed by the user: stays removed
        p1.setSkippedShareExtensions({QStringLiteral(".dctmp")});
        QVERIFY(p1.saveTo(file));
        Preferences p2;
        QVERIFY(p2.load(file));
        QCOMPARE(p2.skippedShareExtensions(), QStringList{QStringLiteral(".dctmp")});

        // saved with the folders, before keys and password stores were added (#371)
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("files:\n  skippedShareExtensions: [.dctmp, .env]\n  skippedShareDefaultsRev: 2\n");
        }
        Preferences p3;
        QVERIFY(p3.load(file));
        const QStringList now = p3.skippedShareExtensions();
        QVERIFY(now.contains(QStringLiteral(".ssh/")) && now.contains(QStringLiteral("id_rsa")));
        QVERIFY(!now.contains(QStringLiteral("@eadir/")));   // the user had removed it
        QCOMPARE(now.count(QStringLiteral(".env")), 1);
    }

    void categoryFallback_keepsIncoming()
    {
        TempDir tmp;
        Preferences p;
        p.load(tmp.filePath(QStringLiteral("none.yaml")));
        const QString incoming = tmp.filePath(QStringLiteral("in"));
        const QString own = tmp.filePath(QStringLiteral("cat"));
        QVERIFY(QDir().mkpath(incoming) && QDir().mkpath(own));
        p.setIncomingDir(incoming);
        DownloadCategory all;
        DownloadCategory cat;
        cat.title = QStringLiteral("NAS");
        cat.incomingPath = own;
        p.setCategories({all, cat});
        QCOMPARE(p.incomingDirForCategory(1), QDir::cleanPath(own));
        QVERIFY(QDir(own).removeRecursively());
        QCOMPARE(p.incomingDirForCategory(1), incoming);
        QTest::ignoreMessage(QtCriticalMsg, QRegularExpression(QStringLiteral("NAS.*not available.*film.mkv.*goes to")));
        p.logCategoryFallback(1, incoming, QStringLiteral("film.mkv"));
        QTest::failOnWarning(QRegularExpression(QStringLiteral("goes to")));
        p.logCategoryFallback(1, own, QStringLiteral("film.mkv"));
        p.logCategoryFallback(0, incoming, QStringLiteral("film.mkv"));
    }

    // -- Validation for new settings ------------------------------------------

    void validate_maxConsPerFiveClamped()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("v_con5.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("network:\n  maxConsPerFive: 999\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.maxConsPerFive(), static_cast<uint16>(50));
    }

    void validate_maxConsPerFiveMinClamped()
    {
        TempDir tmp;
        const auto file = tmp.filePath(QStringLiteral("v_con5min.yaml"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("network:\n  maxConsPerFive: 0\n");
            f.close();
        }

        Preferences prefs;
        QVERIFY(prefs.load(file));
        QCOMPARE(prefs.maxConsPerFive(), static_cast<uint16>(1));
    }

    // AtomicFile does not sync: a crash after its rename can leave the file empty or
    // zero-filled. The last good copy (.bak) loads, the damaged file is kept as .broken
    // and replaced.
    void load_damagedFileRestoredFromBackup()
    {
        TempDir tmp;
        const QString file = tmp.filePath(QStringLiteral("preferences.yml"));
        const QString bak = file + QStringLiteral(".bak");
        const QString broken = file + QStringLiteral(".broken");
        {
            Preferences p;
            p.load(file);   // first run
            p.setNick(QStringLiteral("survivor"));
            QVERIFY(p.save());
        }
        {
            Preferences p;
            QVERIFY(p.load(file));   // a good load: its bytes become the backup
        }
        BackgroundFileWriter::instance().flush();
        QVERIFY(QFile::exists(bak));

        for (const QByteArray& damage : {QByteArray(), QByteArray(4096, '\0'), QByteArray("\r\n  \r\n"),
                                         QByteArray("general: [unclosed")}) {
            writeRaw(file, damage);
            Preferences p;
            QVERIFY(p.load(file));
            QCOMPARE(p.nick(), QStringLiteral("survivor"));
            QCOMPARE(readRaw(broken), damage);
            Preferences again;   // the damaged file was replaced
            QVERIFY(again.load(file));
            QCOMPARE(again.nick(), QStringLiteral("survivor"));
        }
    }

    // Damaged and no usable backup: defaults, the damaged file kept
    void load_damagedWithoutBackupUsesDefaults()
    {
        TempDir tmp;
        const QString file = tmp.filePath(QStringLiteral("preferences.yml"));
        writeRaw(file, QByteArray(1024, '\0'));
        writeRaw(file + QStringLiteral(".bak"), QByteArray());   // damaged too
        Preferences p;
        QVERIFY(!p.load(file));
        QCOMPARE(p.nick(), Preferences().nick());
        QCOMPARE(readRaw(file + QStringLiteral(".broken")), QByteArray(1024, '\0'));
    }

    // peek() (the GUI) neither keeps .broken nor writes a backup
    void peek_damagedFileTouchesNothing()
    {
        TempDir tmp;
        const QString file = tmp.filePath(QStringLiteral("preferences.yml"));
        writeRaw(file, QByteArray());
        Preferences p;
        QVERIFY(!p.peek(file));
        BackgroundFileWriter::instance().flush();
        QVERIFY(!QFile::exists(file + QStringLiteral(".broken")));
        QVERIFY(!QFile::exists(file + QStringLiteral(".bak")));
        QCOMPARE(readRaw(file), QByteArray());
    }

    // account secrets: saved file, an older world-readable one after load and the backup
    void save_fileIsOwnerOnly()
    {
        TempDir tmp;
        const QString file = tmp.filePath(QStringLiteral("preferences.yml"));
        Preferences p;
        QVERIFY(p.saveTo(file));
        QVERIFY(ownerOnly(file));

        QVERIFY(QFile::setPermissions(file, QFile::permissions(file) | QFileDevice::ReadGroup | QFileDevice::ReadOther));
#ifndef Q_OS_WIN
        QVERIFY(!ownerOnly(file));
#endif
        Preferences loaded;
        QVERIFY(loaded.load(file));
        BackgroundFileWriter::instance().flush();
        QVERIFY(ownerOnly(file));
        QVERIFY(QFile::exists(file + QStringLiteral(".bak")));
        QVERIFY(ownerOnly(file + QStringLiteral(".bak")));

        loaded.setNick(QStringLiteral("owner-only"));
        loaded.saveInBackground();
        BackgroundFileWriter::instance().flush();
        QVERIFY(ownerOnly(file));
    }

private:
    static bool ownerOnly(const QString& path)
    {
        return eMule::isOwnerOnly(path);   // Windows: the DACL, permissions() can't tell
    }

    static void writeRaw(const QString& path, const QByteArray& data)
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(f.write(data), data.size());
    }

    static QByteArray readRaw(const QString& path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
    }
};

// MFC CPreferences::IsDynUpEnabled (Preferences.cpp:2742).
void tst_Preferences::isDynUpEnabled_impliedByUnknownCapacity()
{
    Preferences prefs;
    QVERIFY(!prefs.dynUpEnabled());
    QVERIFY(!prefs.isDynUpEnabled());      // default capacity is a figure

    prefs.setMaxGraphUploadRate(0);
    QVERIFY(!prefs.dynUpEnabled());        // the checkbox is not touched
    QVERIFY(prefs.isDynUpEnabled());

    prefs.setMaxGraphUploadRate(500);
    prefs.setDynUpEnabled(true);
    QVERIFY(prefs.isDynUpEnabled());
}

QTEST_MAIN(tst_Preferences)
#include "tst_Preferences.moc"
