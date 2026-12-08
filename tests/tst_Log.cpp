/// @file tst_Log.cpp
/// @brief Tests for Log.h — LogFile, convenience logging functions.

#include "TestHelpers.h"

#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/MapKey.h"
#include "utils/Exceptions.h"
#include "utils/PerfLog.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QTest>
#include <QTextStream>

#include <atomic>
#include <thread>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace eMule;

class tst_Log : public QObject {
    Q_OBJECT

private slots:
    void cleanup();

    // LogFile tests
    void logFile_createAndWrite();
    void logFile_rotation();
    void logFile_reopenAppends();
    void logFile_timestampHasMilliseconds();
    void logFile_rotationKeepsSingleBak();

    // Console message pattern
    void consoleMessagePattern_formatsTimeTagAndCategory();

    // Log file sink
    void logFileSink_splitsDebugIntoVerboseFile();
    void logFileSink_routesKadToItsOwnFile();
    void logFileSink_routesUsenetToItsOwnFile();
    void logFileSink_routesEd3kToItsOwnFiles();
    void logFileSink_routesLeecherToItsOwnFile();
    void logFileSink_disabledWritesNothing();
    void logFileSink_messageHandlerFeedsSink();
    void logFileSink_sharedVerboseGoesToVerboseFile();

    // Console level, repeat gate, lazy lines (#139)
    void consoleLogLevel_fromArgsAndEnv();
    void consoleLogLevel_allows();
    void repeatGate_dropsRepeatsWithinWindow();
    void lazyDebug_skipsMakerWhileDisabled();
    void asyncConsole_unreadTerminalDoesNotBlock();

    // Opcodes compile-time checks
    void opcodes_partsize();
    void opcodes_timeMacros();
    void opcodes_protocolHeaders();

    // MapKey tests
    void hashKeyRef_equality();
    void hashKeyOwn_equality();
    void hashKeyOwn_defaultZero();

    // Exceptions tests
    void emuleException_what();
    void clientException_shouldDelete();
    void ioException_thrown();

    // PerfLog tests
    void perfLog_uninitializedNoOp();

private:
    /// Whole contents of @p path, or an empty string if it does not exist.
    static QString readAll(const QString& path);
};

void tst_Log::cleanup()
{
    // Both are process-wide state: leaving either set would leak into the next
    // test (and, for the pattern, into every later qDebug in this binary).
    qSetMessagePattern(QString());
    closeLogFileSink();
}

// ---------------------------------------------------------------------------
// LogFile
// ---------------------------------------------------------------------------

void tst_Log::logFile_createAndWrite()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("test.log"));

    LogFile lf;
    QVERIFY(lf.create(path));
    QVERIFY(lf.isOpen());
    QVERIFY(lf.log(QStringLiteral("Hello from test")));

    // Verify file contains the message
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString content = QTextStream(&f).readAll();
    QVERIFY(content.contains(QStringLiteral("Hello from test")));
}

void tst_Log::logFile_rotation()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("rotate.log"));

    LogFile lf;
    QVERIFY(lf.create(path, 256));  // very small max size to trigger rotation

    // Write enough data to trigger rotation
    for (int i = 0; i < 20; ++i)
        lf.log(QStringLiteral("Line %1 - padding data to fill").arg(i));

    // The original file should still exist (reopened after rotation)
    QVERIFY(lf.isOpen());
    QVERIFY(QFile::exists(path));
}

void tst_Log::logFile_reopenAppends()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("append.log"));

    {
        LogFile lf;
        QVERIFY(lf.create(path));
        lf.log(QStringLiteral("First"));
    }

    {
        LogFile lf;
        QVERIFY(lf.create(path));
        lf.log(QStringLiteral("Second"));
    }

    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QString content = QTextStream(&f).readAll();
    QVERIFY(content.contains(QStringLiteral("First")));
    QVERIFY(content.contains(QStringLiteral("Second")));
}

// The file carries milliseconds so its lines can be lined up against the
// console output, which uses HH:mm:ss.zzz (installConsoleMessagePattern).
void tst_Log::logFile_timestampHasMilliseconds()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("ms.log"));

    LogFile lf;
    QVERIFY(lf.create(path));
    QVERIFY(lf.log(QStringLiteral("payload")));

    const QString content = readAll(path);
    const QRegularExpression re(
        QStringLiteral(R"(^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}: payload$)"));
    QVERIFY2(re.match(content.trimmed()).hasMatch(), qPrintable(content));
}

// Only one generation is kept, unlike the reference, which names each backup
// after the time the log started and so never deletes any.
void tst_Log::logFile_rotationKeepsSingleBak()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("roll.log"));

    LogFile lf;
    QVERIFY(lf.create(path));   // rotate explicitly, not by size
    lf.log(QStringLiteral("generation one"));
    lf.startNewLogFile();
    lf.log(QStringLiteral("generation two"));
    lf.startNewLogFile();
    lf.log(QStringLiteral("generation three"));

    // The .bak holds the generation before the current one; the oldest is gone.
    QVERIFY(readAll(path).contains(QStringLiteral("generation three")));
    QVERIFY(readAll(path + QStringLiteral(".bak")).contains(QStringLiteral("generation two")));

    const QStringList produced = QDir(tmp.path()).entryList(QDir::Files);
    QCOMPARE(produced.size(), 2);
}

// ---------------------------------------------------------------------------
// Console message pattern
// ---------------------------------------------------------------------------

void tst_Log::consoleMessagePattern_formatsTimeTagAndCategory()
{
    installConsoleMessagePattern(QStringLiteral("core"));

    const QMessageLogContext ctx(__FILE__, __LINE__, Q_FUNC_INFO, "emule.general");
    const QString formatted = qFormatLogMessage(QtInfoMsg, ctx, QStringLiteral("hello"));

    const QRegularExpression re(
        QStringLiteral(R"(^\d{2}:\d{2}:\d{2}\.\d{3} \[core\] emule\.general: hello$)"));
    QVERIFY2(re.match(formatted).hasMatch(), qPrintable(formatted));

    // "gui" is a character shorter — padding keeps the category column aligned.
    installConsoleMessagePattern(QStringLiteral("gui"));
    QVERIFY(qFormatLogMessage(QtInfoMsg, ctx, QStringLiteral("hello"))
                .contains(QStringLiteral("[gui ] emule.general: hello")));
}

// ---------------------------------------------------------------------------
// Log file sink
// ---------------------------------------------------------------------------

void tst_Log::logFileSink_splitsDebugIntoVerboseFile()
{
    eMule::testing::TempDir tmp;
    applyLogFileSink(tmp.path(), QStringLiteral("emuleqt"), true, 1048576);

    writeToLogFileSink(QtInfoMsg, "emule.general", QStringLiteral("an info line"));
    writeToLogFileSink(QtWarningMsg, "emule.general", QStringLiteral("a warning line"));
    writeToLogFileSink(QtDebugMsg, "emule.net", QStringLiteral("a debug line"));
    closeLogFileSink();

    const QString main = readAll(tmp.filePath(QStringLiteral("emuleqt.log")));
    const QString verbose = readAll(tmp.filePath(QStringLiteral("emuleqt_Verbose.log")));
    const QString kad = readAll(tmp.filePath(QStringLiteral("emuleqt_Kad.log")));

    // Debug is the reference's LOG_DEBUG: verbose file only, never the main one.
    QVERIFY(main.contains(QStringLiteral("emule.general: an info line")));
    QVERIFY(main.contains(QStringLiteral("emule.general: a warning line")));
    QVERIFY(!main.contains(QStringLiteral("a debug line")));

    QVERIFY(verbose.contains(QStringLiteral("emule.net: a debug line")));
    QVERIFY(!verbose.contains(QStringLiteral("an info line")));

    // Only emule.kad reaches the Kad file — a non-Kad debug line must not.
    QVERIFY(kad.isEmpty());
    QVERIFY(readAll(tmp.filePath(QStringLiteral("emuleqt_Usenet.log"))).isEmpty());
}

// Kad is routed by category, not by severity, so that the file holds the same
// lines as the GUI's Kad tab and the verbose log is left readable.
void tst_Log::logFileSink_routesKadToItsOwnFile()
{
    eMule::testing::TempDir tmp;
    applyLogFileSink(tmp.path(), QStringLiteral("emulecored"), true, 1048576);

    writeToLogFileSink(QtDebugMsg, "emule.kad", QStringLiteral("a kad line"));
    writeToLogFileSink(QtWarningMsg, "emule.kad", QStringLiteral("a kad warning"));
    writeToLogFileSink(QtDebugMsg, "emule.net", QStringLiteral("a net line"));
    closeLogFileSink();

    const QString main = readAll(tmp.filePath(QStringLiteral("emulecored.log")));
    const QString verbose = readAll(tmp.filePath(QStringLiteral("emulecored_Verbose.log")));
    const QString kad = readAll(tmp.filePath(QStringLiteral("emulecored_Kad.log")));

    QVERIFY(kad.contains(QStringLiteral("emule.kad: a kad line")));
    // Category beats severity: a non-debug Kad line stays out of the main file.
    QVERIFY(kad.contains(QStringLiteral("emule.kad: a kad warning")));
    QVERIFY(!main.contains(QStringLiteral("a kad warning")));

    QVERIFY(!verbose.contains(QStringLiteral("a kad line")));
    QVERIFY(verbose.contains(QStringLiteral("emule.net: a net line")));
    QVERIFY(!kad.contains(QStringLiteral("a net line")));
}

// Usenet has its own GUI tab, so its own file, whatever the severity.
void tst_Log::logFileSink_routesUsenetToItsOwnFile()
{
    eMule::testing::TempDir tmp;
    installLogFileMessageHandler();
    applyLogFileSink(tmp.path(), QStringLiteral("emulecored"), true, 1048576);

    logUsenet(QStringLiteral("a usenet info"));
    logUsenetWarning(QStringLiteral("a usenet warning"));
    writeToLogFileSink(QtDebugMsg, "emule.usenet", QStringLiteral("a usenet debug"));
    writeToLogFileSink(QtDebugMsg, "emule.kad", QStringLiteral("a kad line"));
    closeLogFileSink();

    const QString main = readAll(tmp.filePath(QStringLiteral("emulecored.log")));
    const QString verbose = readAll(tmp.filePath(QStringLiteral("emulecored_Verbose.log")));
    const QString kad = readAll(tmp.filePath(QStringLiteral("emulecored_Kad.log")));
    const QString usenet = readAll(tmp.filePath(QStringLiteral("emulecored_Usenet.log")));

    QVERIFY(usenet.contains(QStringLiteral("emule.usenet: a usenet info")));
    QVERIFY(usenet.contains(QStringLiteral("emule.usenet: a usenet warning")));
    QVERIFY(usenet.contains(QStringLiteral("emule.usenet: a usenet debug")));
    QVERIFY(!usenet.contains(QStringLiteral("a kad line")));
    QVERIFY(!main.contains(QStringLiteral("usenet")));
    QVERIFY(!verbose.contains(QStringLiteral("usenet")));
    QVERIFY(!kad.contains(QStringLiteral("usenet")));
}

// ed3k has its own GUI tabs (ed3k, ed3k Verbose, ed3k Kad), so its own two files.
void tst_Log::logFileSink_routesEd3kToItsOwnFiles()
{
    eMule::testing::TempDir tmp;
    installLogFileMessageHandler();
    applyLogFileSink(tmp.path(), QStringLiteral("emulecored"), true, 1048576);

    logEd3k(QStringLiteral("an ed3k info"));
    writeToLogFileSink(QtDebugMsg, "emule.ed3k", QStringLiteral("an ed3k debug"));
    logEd3kKadWarning(QStringLiteral("an ed3k kad warning"));
    writeToLogFileSink(QtDebugMsg, "emule.ed3k.kad", QStringLiteral("an ed3k kad debug"));
    closeLogFileSink();

    const QString main = readAll(tmp.filePath(QStringLiteral("emulecored.log")));
    const QString verbose = readAll(tmp.filePath(QStringLiteral("emulecored_Verbose.log")));
    const QString ed3k = readAll(tmp.filePath(QStringLiteral("emulecored_Ed3k.log")));
    const QString ed3kKad = readAll(tmp.filePath(QStringLiteral("emulecored_Ed3kKad.log")));

    QVERIFY(ed3k.contains(QStringLiteral("emule.ed3k: an ed3k info")));
    QVERIFY(ed3k.contains(QStringLiteral("emule.ed3k: an ed3k debug")));
    QVERIFY(!ed3k.contains(QStringLiteral("kad")));
    QVERIFY(ed3kKad.contains(QStringLiteral("emule.ed3k.kad: an ed3k kad warning")));
    QVERIFY(ed3kKad.contains(QStringLiteral("emule.ed3k.kad: an ed3k kad debug")));
    QVERIFY(!main.contains(QStringLiteral("ed3k")));
    QVERIFY(!verbose.contains(QStringLiteral("ed3k")));
}

// Bans have their own GUI tab (Leecher), so their own file.
void tst_Log::logFileSink_routesLeecherToItsOwnFile()
{
    eMule::testing::TempDir tmp;
    installLogFileMessageHandler();
    applyLogFileSink(tmp.path(), QStringLiteral("emulecored"), true, 1048576);

    logLeecher(QStringLiteral("Banned: a leecher"));
    logInfo(QStringLiteral("a general line"));
    closeLogFileSink();

    const QString main = readAll(tmp.filePath(QStringLiteral("emulecored.log")));
    const QString leecher = readAll(tmp.filePath(QStringLiteral("emulecored_Leecher.log")));

    QVERIFY(leecher.contains(QStringLiteral("emule.leecher: Banned: a leecher")));
    QVERIFY(!leecher.contains(QStringLiteral("general")));
    QVERIFY(!main.contains(QStringLiteral("leecher")));
}

void tst_Log::logFileSink_disabledWritesNothing()
{
    eMule::testing::TempDir tmp;
    applyLogFileSink(tmp.path(), QStringLiteral("emulecored"), false, 1048576);

    writeToLogFileSink(QtInfoMsg, "emule.general", QStringLiteral("dropped"));
    writeToLogFileSink(QtDebugMsg, "emule.kad", QStringLiteral("dropped"));

    // Not merely empty — a disabled sink must not create the files at all.
    QCOMPARE(QDir(tmp.path()).entryList(QDir::Files).size(), 0);
}

// The handler is what carries real log calls into the sink. It is installed at
// the top of main() in both binaries, so it also catches startup lines emitted
// before the daemon's forwarder or the GUI's LogWidget exist.
void tst_Log::logFileSink_messageHandlerFeedsSink()
{
    eMule::testing::TempDir tmp;
    installLogFileMessageHandler();   // idempotent — safe to repeat across tests
    applyLogFileSink(tmp.path(), QStringLiteral("emulecored"), true, 1048576);

    logInfo(QStringLiteral("routed through the handler"));
    closeLogFileSink();

    QVERIFY(readAll(tmp.filePath(QStringLiteral("emulecored.log")))
                .contains(QStringLiteral("emule.general: routed through the handler")));
}

void tst_Log::logFileSink_sharedVerboseGoesToVerboseFile()
{
    eMule::testing::TempDir tmp;
    applyLogFileSink(tmp.path(), QStringLiteral("emuleqt"), true, 1048576);
    writeToLogFileSink(QtDebugMsg, "emule.sharedv", QStringLiteral("Hashing file: \"a\""));
    closeLogFileSink();
    QVERIFY(readAll(tmp.filePath(QStringLiteral("emuleqt_Verbose.log")))
                .contains(QStringLiteral("emule.sharedv: Hashing file: \"a\"")));
    QVERIFY(readAll(tmp.filePath(QStringLiteral("emuleqt.log"))).isEmpty());
}

// ---------------------------------------------------------------------------
// Console level, repeat gate, lazy lines
// ---------------------------------------------------------------------------

void tst_Log::consoleLogLevel_fromArgsAndEnv()
{
    const QByteArray saved = qgetenv("EMULE_LOG_LEVEL");
    qunsetenv("EMULE_LOG_LEVEL");
    const QString app = QStringLiteral("emulecored");
    QCOMPARE(consoleLogLevelFromArgs({app}), kConsoleLogLevelAll);
    QCOMPARE(consoleLogLevelFromArgs({app, QStringLiteral("--log-level"), QStringLiteral("1")}), 1);
    QCOMPARE(consoleLogLevelFromArgs({app, QStringLiteral("--log-level=0")}), 0);
    QCOMPARE(consoleLogLevelFromArgs({app, QStringLiteral("--log-level=9")}), kConsoleLogLevelAll);
    QCOMPARE(consoleLogLevelFromArgs({app, QStringLiteral("--log-level"), QStringLiteral("x")}),
             kConsoleLogLevelAll);
    qputenv("EMULE_LOG_LEVEL", "2");
    QCOMPARE(consoleLogLevelFromArgs({app}), 2);
    // the argument wins over the environment
    QCOMPARE(consoleLogLevelFromArgs({app, QStringLiteral("--log-level=1")}), 1);
    if (saved.isNull())
        qunsetenv("EMULE_LOG_LEVEL");
    else
        qputenv("EMULE_LOG_LEVEL", saved);
}

void tst_Log::consoleLogLevel_allows()
{
    // 0: nothing but fatal
    QVERIFY(!consoleLogAllows(0, QtCriticalMsg, "emule.general"));
    QVERIFY(consoleLogAllows(0, QtFatalMsg, "qt.core"));
    // 1: errors of any category, status and server lines
    QVERIFY(consoleLogAllows(1, QtCriticalMsg, "emule.kad"));
    QVERIFY(consoleLogAllows(1, QtInfoMsg, "emule.status"));
    QVERIFY(consoleLogAllows(1, QtWarningMsg, "emule.server"));
    QVERIFY(!consoleLogAllows(1, QtInfoMsg, "emule.general"));
    QVERIFY(!consoleLogAllows(1, QtWarningMsg, "qt.network.ssl"));
    // 2: + main log; network tabs and debug stay off
    QVERIFY(consoleLogAllows(2, QtInfoMsg, "emule.general"));
    QVERIFY(consoleLogAllows(2, QtWarningMsg, "emule.general"));
    QVERIFY(!consoleLogAllows(2, QtDebugMsg, "emule.general"));
    QVERIFY(!consoleLogAllows(2, QtInfoMsg, "emule.usenet"));
    QVERIFY(!consoleLogAllows(2, QtInfoMsg, "emule.torrent"));
    // 3: everything
    QVERIFY(consoleLogAllows(3, QtDebugMsg, "emule.kad"));
    QVERIFY(consoleLogAllows(3, QtWarningMsg, "qt.network.ssl"));
}

void tst_Log::repeatGate_dropsRepeatsWithinWindow()
{
    LogRepeatGate gate(50);
    const QString a = QStringLiteral("i2p_error");
    QCOMPARE(gate.filter(a, a), a);
    QVERIFY(gate.filter(a, a).isEmpty());
    QVERIFY(gate.filter(a, a).isEmpty());
    // another key is its own line
    QCOMPARE(gate.filter(QStringLiteral("b"), QStringLiteral("b")), QStringLiteral("b"));
    QTest::qWait(80);
    QCOMPARE(gate.filter(a, a), QStringLiteral("i2p_error (2 more hidden)"));
    QVERIFY(gate.filter(a, a).isEmpty());
}

void tst_Log::lazyDebug_skipsMakerWhileDisabled()
{
    int calls = 0;
    const auto make = [&calls]() -> QString {
        ++calls;
        return QStringLiteral("lazy line");
    };
    QLoggingCategory::setFilterRules(QStringLiteral("emule.general.debug=false"));
    logDebug(make);
    QCOMPARE(calls, 0);
    QLoggingCategory::setFilterRules(QStringLiteral("emule.general.debug=true"));
    logDebug(make);
    QCOMPARE(calls, 1);
    QLoggingCategory::setFilterRules({});
}

void tst_Log::asyncConsole_unreadTerminalDoesNotBlock()
{
#ifdef Q_OS_WIN
    QSKIP("pipe rig is POSIX");
#else
    // stderr into a pipe nobody reads yet: 64 KiB fills, a direct write would block
    int fds[2];
    QCOMPARE(::pipe(fds), 0);
    std::fflush(stderr);
    const int savedErr = ::dup(STDERR_FILENO);
    ::dup2(fds[1], STDERR_FILENO);
    ::close(fds[1]);
    const QtMessageHandler qtest = qInstallMessageHandler(nullptr);
    qInstallMessageHandler(qtest);
    qputenv("QT_FORCE_STDERR_LOGGING", "1");
    qInstallMessageHandler(nullptr);   // async wraps Qt's own, as in main()
    installConsoleMessagePattern(QStringLiteral("test"));
    installAsyncConsole();

    const QByteArray pad(200, 'x');
    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < 2000; ++i)
        qInfo().noquote() << "async line" << i << pad;
    qInfo().noquote() << "async last line";
    QVERIFY2(timer.elapsed() < 2000, "logging waited on the unread pipe");

    // now read: every line arrives, in order
    QByteArray got;
    std::atomic_bool stop{false};
    std::thread reader([&] {
        char buf[65536];
        ::fcntl(fds[0], F_SETFL, O_NONBLOCK);
        while (!stop) {
            const ssize_t n = ::read(fds[0], buf, sizeof buf);
            if (n > 0)
                got.append(buf, n);
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    flushAsyncConsole(5000);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop = true;
    reader.join();

    std::fflush(stderr);
    ::dup2(savedErr, STDERR_FILENO);
    ::close(savedErr);
    ::close(fds[0]);
    qInstallMessageHandler(qtest);
    qunsetenv("QT_FORCE_STDERR_LOGGING");

    QVERIFY(got.contains("async line 0 "));
    QVERIFY(got.contains("async line 1999 "));
    QVERIFY(got.indexOf("async line 1999 ") < got.indexOf("async last line"));
#endif
}

// ---------------------------------------------------------------------------
// Opcodes compile-time checks
// ---------------------------------------------------------------------------

void tst_Log::opcodes_partsize()
{
    // PARTSIZE must be uint64 and match 9728000
    static_assert(PARTSIZE == UINT64_C(9728000));
    static_assert(MAX_EMULE_FILE_SIZE == UINT64_C(0x4000000000));
    QVERIFY(true);
}

void tst_Log::opcodes_timeMacros()
{
    static_assert(SEC(1) == 1);
    static_assert(MIN2S(1) == 60);
    static_assert(HR2S(1) == 3600);
    static_assert(DAY2S(1) == 86400);
    static_assert(SEC2MS(1) == 1000);
    static_assert(MIN2MS(1) == 60000);
    QVERIFY(true);
}

void tst_Log::opcodes_protocolHeaders()
{
    static_assert(OP_EDONKEYHEADER == 0xE3);
    static_assert(OP_KADEMLIAHEADER == 0xE4);
    static_assert(OP_EMULEPROT == 0xC5);
    static_assert(UNLIMITED == UINT32_MAX);
    QVERIFY(true);
}

// ---------------------------------------------------------------------------
// MapKey
// ---------------------------------------------------------------------------

void tst_Log::hashKeyRef_equality()
{
    const std::array<uint8, 16> h1 = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const std::array<uint8, 16> h2 = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    std::array<uint8, 16> h3 = {};

    HashKeyRef a(h1.data());
    HashKeyRef b(h2.data());
    HashKeyRef c(h3.data());

    QVERIFY(a == b);
    QVERIFY(!(a == c));
}

void tst_Log::hashKeyOwn_equality()
{
    const std::array<uint8, 16> h = {0xDE,0xAD,0xBE,0xEF, 1,2,3,4, 5,6,7,8, 9,10,11,12};
    HashKeyOwn a(h.data());
    HashKeyOwn b(h.data());
    HashKeyOwn c; // zero

    QVERIFY(a == b);
    QVERIFY(!(a == c));
}

void tst_Log::hashKeyOwn_defaultZero()
{
    HashKeyOwn key;
    const std::array<uint8, 16> zero = {};
    QVERIFY(md4equ(key.data(), zero.data()));
}

// ---------------------------------------------------------------------------
// Exceptions
// ---------------------------------------------------------------------------

void tst_Log::emuleException_what()
{
    volatile bool doThrow = true;   // opaque: keeps the no-throw path reachable
    try {
        if (doThrow)
            throw EmuleException("test error");
    } catch (const std::runtime_error& e) {
        QCOMPARE(std::string(e.what()), std::string("test error"));
        return;
    }
    QFAIL("Exception not caught");
}

void tst_Log::clientException_shouldDelete()
{
    ClientException ex("client error", true);
    QVERIFY(ex.shouldDelete());
    QCOMPARE(std::string(ex.what()), std::string("client error"));

    ClientException ex2("no delete", false);
    QVERIFY(!ex2.shouldDelete());
}

void tst_Log::ioException_thrown()
{
    volatile bool doThrow = true;   // opaque: keeps the macro's no-throw path reachable
    QVERIFY_THROWS_EXCEPTION(IOException, if (doThrow) throw IOException("io error"));
}

// ---------------------------------------------------------------------------
// PerfLog
// ---------------------------------------------------------------------------

void tst_Log::perfLog_uninitializedNoOp()
{
    PerfLog pl;
    // Should be a no-op when not initialized
    pl.logSamples(100, 200, 10, 20);
    pl.shutdown();
    QVERIFY(true);
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

QString tst_Log::readAll(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return {};
    return QTextStream(&f).readAll();
}

QTEST_MAIN(tst_Log)
#include "tst_Log.moc"
