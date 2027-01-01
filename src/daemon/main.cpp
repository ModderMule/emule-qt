/// @file main.cpp
/// @brief Entry point for the headless eMule core daemon.
///
/// With no command flags, starts the daemon normally.
/// With a command flag (--add-link, --connect, etc.), connects to a running
/// daemon via IPC, sends the command, prints the result, and exits.

#include "CommandLineExec.h"
#include "DaemonApp.h"
#include "WinShutdownHandler.h"

#include "app/AppConfig.h"
#include "app/ConfigBackup.h"
#include "app/InstallerCopy.h"
#ifdef EMULE_HAVE_ED3K
#include "Ed3kBootstrap.h"
#include "Ed3kStore.h"

#include <QSaveFile>
#endif
#include "app/TranslationRouter.h"
#include "files/PartFileConvert.h"
#include "prefs/LegacyConfigImport.h"
#include "prefs/LegacyIdentityImport.h"
#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/BundleEnvironment.h"
#include "utils/CrashHandler.h"
#include "utils/OtherFunctions.h"
#include "utils/Log.h"
#include "utils/SidecarProcess.h"
#include "utils/StallWatchdog.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QLockFile>
#include <QSysInfo>
#include <QTcpServer>
#include <QTimer>
#include <QProcess>
#include <QThreadPool>
#include <QLoggingCategory>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#ifndef Q_OS_WIN
#include <cerrno>
#include <csignal>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

static int s_sigFd[2];
/// A signal came before the event loop ran: quit() would be lost then.
static std::atomic<bool> s_signalQuit{false};

static void unixSignalHandler(int)
{
    // Async-signal-safe: just write a byte to wake the signal thread
    char a = 1;
    ::write(s_sigFd[1], &a, sizeof(a));
}

/// macOS starts programs with 256 open files, Linux with 1024: too few for peers + shared
/// files + hosters. Once out, accept() fails and we look firewalled.
static void raiseOpenFileLimit()
{
    constexpr rlim_t kWanted = 10240;   // macOS OPEN_MAX: more may be refused
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY
        || limit.rlim_cur >= kWanted)
        return;
    limit.rlim_cur = limit.rlim_max == RLIM_INFINITY ? kWanted : std::min(kWanted, limit.rlim_max);
    ::setrlimit(RLIMIT_NOFILE, &limit);
}
#endif

namespace {

/// Quit asked, by a signal or once the event loop ended: past this the process ends anyway.
/// BT waits 5 s for resume data at most; the rest is quick.
constexpr std::chrono::seconds kQuitDeadline{90};
/// Stall limit while the core stops: a stack every 20 s of a hung step
constexpr std::chrono::seconds kStopStallLimit{20};

/// main() has returned: statics may be gone, no more logging.
std::atomic<bool> s_mainReturned{false};

/// Ends the process kQuitDeadline after the first call, whatever hangs: the teardown, a
/// stuck event loop, QCoreApplication's wait for the thread pool. A core stuck there kept
/// running with no GUI, burning CPU, and its i2pd with it (#129). Never disarmed: a clean
/// exit simply comes first. Owned sidecars (i2pd, java) are ended before.
void armQuitDeadline()
{
    static std::atomic<bool> armed{false};
    if (armed.exchange(true))
        return;
    std::thread([] {
        std::this_thread::sleep_for(kQuitDeadline);
        const auto limit = static_cast<long long>(kQuitDeadline.count());
        // Log from a thread of its own: the hung one may hold the log's lock
        if (!s_mainReturned.load())
            std::thread([] {
                eMule::logError(QStringLiteral("Shutdown hung for %1 s, exiting now")
                                    .arg(static_cast<long long>(kQuitDeadline.count())));
            }).detach();
        std::fprintf(stderr, "emulecored: shutdown hung for %lld s, exiting now\n", limit);
        eMule::SidecarProcess::signalAll(false);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        eMule::SidecarProcess::signalAll(true);
        std::fflush(nullptr);
        std::_Exit(3);
    }).detach();
}

/// The end of a clean stop that left threads in reads on a slow disk (DaemonApp::leftThreads):
/// what returning from main() would still do, without the destructors those threads need.
[[noreturn]] void exitLeavingThreads(int result)
{
    QThreadPool::globalInstance()->waitForDone();   // as ~QCoreApplication
    eMule::BackgroundFileWriter::instance().flush();
    eMule::SidecarProcess::signalAll(false);
    eMule::flushLogFileSink(1000);
    eMule::flushAsyncConsole(1000);
    std::fflush(nullptr);
    std::_Exit(result);
}

/// Nothing listens on the IPC port: a bind probe, as the GUI's.
bool ipcPortFree(const QString& host, uint16_t port)
{
    QTcpServer probe;
    return probe.listen(eMule::Preferences::ipcBindAddressOf(host), port);
}

/// Take @p lock. A holder that serves no IPC on @p ipcPort is a core still shutting
/// down: the GUI starts the next one right after asking the last to quit, and that
/// one may take a while to save. Waited out past its watchdog. 0 = no wait.
bool lockAfterStop(QLockFile& lock, const QString& ipcHost, uint16_t ipcPort)
{
    if (lock.tryLock(2000))
        return true;
    // Past kQuitDeadline, so a hung core is gone by then
    const QDeadlineTimer deadline(std::chrono::seconds(100));
    bool told = false;
    while (lock.error() == QLockFile::LockFailedError) {
        qint64 holderPid = 0;
        QString holderHost;
        const bool known = lock.getLockInfo(&holderPid, &holderHost, nullptr);
        // Our own pid in it: a container's PID 1 again after a restart
        if (known && holderPid == QCoreApplication::applicationPid()) {
            lock.removeStaleLockFile();
            return lock.tryLock(0);
        }
        // Other host name: recreated container (new hostname, its pid may be our GUI) or
        // renamed machine; Qt never calls that stale with staleLockTime 0. Removal takes
        // the file's flock, so it fails while a live core still holds the lock
        if (known && !holderHost.isEmpty() && holderHost != QSysInfo::machineHostName()
            && lock.removeStaleLockFile()) {
            eMule::logInfo(QStringLiteral("Removed the stale core lock of pid %1 on host %2")
                               .arg(eMule::argStr(holderPid), holderHost));
            return lock.tryLock(0);
        }
        if (ipcPort == 0 || deadline.hasExpired() || !ipcPortFree(ipcHost, ipcPort))
            return false;
        if (!told) {
            eMule::logInfo(QStringLiteral("Waiting for the previous core (pid %1) to finish "
                                          "shutting down...").arg(holderPid));
            told = true;
        }
        if (lock.tryLock(1000))
            return true;
    }
    return false;
}

/// Left by a core until its clean exit: still there at a start, the last core died
/// without a word (report 58: killed, or a crash the handler could not write)
QString runMarkerPath(const QString& configDir)
{
    return configDir + QStringLiteral("/emulecored.running");
}

/// What the last run left behind when it did not reach its clean exit; empty: it did.
QString lastRunNote(const QString& configDir)
{
    QFile marker(runMarkerPath(configDir));
    if (!marker.open(QIODevice::ReadOnly))
        return {};
    const QString pid = QString::fromLatin1(marker.readAll().trimmed());
    const QDateTime since = QFileInfo(marker).lastModified();
    const QFileInfoList dumps = QDir(eMule::CrashHandler::crashDir())
        .entryInfoList({QStringLiteral("*.crash"), QStringLiteral("*.dmp")}, QDir::Files, QDir::Time);
    const QString dump = !dumps.isEmpty() && dumps.first().lastModified() >= since
        ? dumps.first().fileName()
        : QStringLiteral("none, killed by the system or a signal?");
    return QStringLiteral("The previous core (pid %1, started %2) ended without shutting down; crash dump: %3")
        .arg(pid.isEmpty() ? QStringLiteral("?") : pid, since.toString(Qt::ISODate), dump);
}

void writeRunMarker(const QString& configDir)
{
    QFile marker(runMarkerPath(configDir));
    if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate))
        marker.write(QByteArray::number(QCoreApplication::applicationPid()));
}

/// Reads the whole exe into memory on a worker. Else the main thread waits for the disk at each
/// page it first touches: 8 s stall in the core start on a busy disk (report 104).
void prefetchOwnImage()
{
#ifdef Q_OS_WIN
    std::thread([] {
        auto* base = reinterpret_cast<BYTE*>(::GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        WIN32_MEMORY_RANGE_ENTRY range{base, nt->OptionalHeader.SizeOfImage};
        ::PrefetchVirtualMemory(::GetCurrentProcess(), 1, &range, 0);   // a hint: failing costs nothing
    }).detach();
#endif
}

} // namespace

int main(int argc, char* argv[])
{
#ifndef Q_OS_WIN
    // Ignore SIGPIPE — writing to a disconnected client socket must not kill the daemon.
    std::signal(SIGPIPE, SIG_IGN);
    raiseOpenFileLimit();
#endif

    // Before anything is started from here
    eMule::restoreSystemLibraryPath();

    QCoreApplication app(argc, argv);

    // Before anything can log: scripts/debug-gui.sh runs the daemon and the GUI
    // into one terminal, so every console line needs a time and a process tag.
    eMule::installConsoleMessagePattern(QStringLiteral("core"));
    // A terminal that stops reading must not stall the caller
    eMule::installAsyncConsole();
    // --log-level / EMULE_LOG_LEVEL: quiets the console only (#139), wraps Qt's own
    // console output, so it goes before the file and log-tab handlers
    eMule::installConsoleLogFilter(eMule::consoleLogLevelFromArgs(app.arguments()));
    // Installed here, not in installLogForwarder(), so the file also captures
    // the lines emitted before DaemonApp exists. The sink stays closed until
    // applyLogFileSettings() below opens it.
    eMule::installLogFileMessageHandler();

#ifndef Q_OS_WIN
    // Self-pipe trick: SIGTERM/SIGINT/SIGHUP become a graceful quit. Read on a thread of
    // its own, not by the event loop: a stuck loop never saw them, and the deadline must
    // start even then (#129).
    ::socketpair(AF_UNIX, SOCK_STREAM, 0, s_sigFd);
    std::thread([fd = s_sigFd[0]] {
        char tmp;
        for (;;) {
            const ssize_t n = ::read(fd, &tmp, sizeof(tmp));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return;
            if (s_signalQuit.exchange(true))
                continue;
            armQuitDeadline();
            QCoreApplication* const core = QCoreApplication::instance();
            if (!core)
                continue;
            QMetaObject::invokeMethod(core, [] {
                eMule::logInfo(QStringLiteral("Signal received — shutting down gracefully..."));
                QCoreApplication::quit();
            }, Qt::QueuedConnection);
        }
    }).detach();
    std::signal(SIGTERM, unixSignalHandler);
    std::signal(SIGINT,  unixSignalHandler);
    std::signal(SIGHUP,  unixSignalHandler);
#endif
#ifdef Q_OS_LINUX
    QCoreApplication::setApplicationName(QStringLiteral("Core"));
#else
    QCoreApplication::setApplicationName(QStringLiteral("eMule Qt Core"));
#endif
    QCoreApplication::setApplicationVersion(eMule::kAppVersion);
    QCoreApplication::setOrganizationName(QStringLiteral("eMule"));

    eMule::CommandLineExec cli;
    cli.parse(app);

    // -- Load preferences (needed for IPC port in both modes) -----------------

    if (!cli.configOverride().isEmpty())
        eMule::AppConfig::setConfigDirOverride(cli.configOverride());
    const QString configDir = eMule::AppConfig::configDir();
    eMule::CrashHandler::install(configDir + QStringLiteral("/crashes"));

    const QString prefsPath = configDir + QStringLiteral("/preferences.yml");
#ifdef EMULE_HAVE_ED3K
    // a new identity's user hash says "also ed3k" (ed3k Protocol.md §14.2)
    eMule::Preferences::setUserHashSource([configDir] {
        QString error;
        auto hash = eMule::ed3k::derivedUserHash(configDir, &error);
        if (!hash)
            eMule::logWarning(QStringLiteral("ed3k key file: %1; random user hash").arg(error));
        return hash;
    });
#endif
    eMule::thePrefs.load(prefsPath);

    // -- offline export of the saved ed3k contacts (bootstrap.md §3), then exit --
    if (const QString out = cli.exportEd3kNodes(); !out.isEmpty()) {
#ifdef EMULE_HAVE_ED3K
        const auto file = eMule::ed3k::Ed3kBootstrap::exportSaved(configDir, cli.exportComment());
        if (!file) {
            std::fprintf(stderr, "export failed: %s\n", qPrintable(file.error()));
            return 1;
        }
        QSaveFile f(out);
        if (!f.open(QIODevice::WriteOnly) || f.write(*file) != file->size() || !f.commit()) {
            std::fprintf(stderr, "cannot write %s\n", qPrintable(out));
            return 1;
        }
        std::printf("wrote %s (%lld bytes)\n", qPrintable(out), static_cast<long long>(file->size()));
        return 0;
#else
        std::fprintf(stderr, "built without ed3k\n");
        return 1;
#endif
    }

    // -- CLI command mode: send to running daemon and exit --------------------

    if (cli.hasCommand())
        return cli.execCommand(app);

    // -- Normal daemon startup ------------------------------------------------

    // One core per profile. The GUI reads this lock to tell our core from another
    // profile's on the same IPC port (issue #49).
    // A reason left by an earlier failed start must not outlive it
    eMule::AppConfig::clearCoreStartFailure(configDir);
    const auto failStart = [&configDir](const QString& reason) {
        eMule::logError(reason);
        eMule::AppConfig::writeCoreStartFailure(configDir, reason);
        return 1;
    };

    // Determine IPC target, also for the lock wait below
    const QString ipcHost = eMule::thePrefs.ipcListenAddress();
    uint16_t ipcPort = eMule::thePrefs.ipcPort();
    if (cli.portOverride() != 0)
        ipcPort = cli.portOverride();

    QLockFile coreLock(eMule::AppConfig::coreLockPath(configDir));
    coreLock.setStaleLockTime(0);   // only a dead holder makes it stale, never age
    if (!lockAfterStop(coreLock, ipcHost, ipcPort)) {
        // Only LockFailedError means another core; the rest is the dir itself
        const QString lockPath = eMule::AppConfig::coreLockPath(configDir);
        switch (coreLock.error()) {
        case QLockFile::LockFailedError: {
            qint64 holderPid = 0;
            QString holderHost;
            (void)coreLock.getLockInfo(&holderPid, &holderHost, nullptr);
            return failStart(QStringLiteral("Another core (pid %1) is already running with the "
                                            "config at %2").arg(eMule::argStr(holderPid), eMule::argStr(configDir)));
        }
        case QLockFile::PermissionError:
            return failStart(QStringLiteral("Cannot create the lock file %1: permission denied. "
                                            "The config dir is not writable (antivirus or "
                                            "Controlled Folder Access may block it).")
                                 .arg(QDir::toNativeSeparators(lockPath)));
        case QLockFile::UnknownError:
        case QLockFile::NoError:
            break;
        }
        return failStart(QStringLiteral("Cannot create the lock file %1 (unknown error).")
                             .arg(QDir::toNativeSeparators(lockPath)));
    }

    // Tools › Restore Config: the staged backup goes in before anything else reads the folder
    if (const auto restored = eMule::ConfigBackup::applyPending(configDir)) {
        eMule::thePrefs.load(prefsPath);
        if (restored->error.isEmpty())
            eMule::ConfigBackup::keepConnectionSettings(restored->undoFolder, eMule::thePrefs);
    }

    // Windows reserves port blocks at boot (Hyper-V, WSL2, Docker): move off one and
    // save it, so the GUI dials the same. A --port given by hand stays.
    if (cli.portOverride() == 0 && eMule::Preferences::ipcPortReserved(ipcHost, ipcPort)) {
        const QList<uint16_t> ownPorts{eMule::thePrefs.port(), eMule::thePrefs.udpPort(),
                                       eMule::thePrefs.webServerPort(),
                                       eMule::thePrefs.btListenPort()};
        if (const uint16_t moved = eMule::Preferences::freeIpcPort(ipcHost, ipcPort, ownPorts);
            moved != 0) {
            eMule::logWarning(QStringLiteral("IPC port %1 is reserved by the system, using %2")
                                  .arg(ipcPort).arg(moved));
            ipcPort = moved;
            eMule::thePrefs.setIpcPort(moved);
            eMule::thePrefs.save();
        }
    }

#ifdef EMULE_HAVE_ED3K
    // §14.2: a derived hash must name our node, else peers dial a node that is gone and
    // never match us on ed3k (node.key lost or replaced after the hash was made)
    if (const auto fresh = eMule::ed3k::staleDerivedUserHash(configDir, eMule::thePrefs.userHash())) {
        const auto hex = [](const std::array<uint8_t, 16>& h) {
            return eMule::encodeBase16(std::span<const uint8_t>(h.data(), h.size()));
        };
        eMule::logWarning(QStringLiteral("User hash %1 does not match the ed3k node; derived again: %2")
                              .arg(hex(eMule::thePrefs.userHash()), hex(*fresh)));
        eMule::thePrefs.setUserHash(*fresh);
        eMule::thePrefs.save();
    }
#endif

    // One default core per user, wherever it was installed: the setup's per-user
    // config has a profile lock of its own. A --config profile or a portable copy
    // stays separate, unless a --config names the default one.
    // Only built in here: its path creates ~/eMuleQt, which a --config profile never needs (#153)
    std::optional<QLockFile> userLockHolder;
    const eMule::AppConfig::UserCore lastUserCore = eMule::AppConfig::lastUserCore();
    if (!eMule::AppConfig::isPortableProfile()
        && (cli.configOverride().isEmpty()
            || eMule::AppConfig::sameDir(configDir, lastUserCore.configDir))) {
        QLockFile& userLock = userLockHolder.emplace(eMule::AppConfig::userCoreLockPath());
        userLock.setStaleLockTime(0);
        // No wait: a holder with our profile was gone once the lock above was ours
        if (lockAfterStop(userLock, ipcHost, 0)) {
            // In an AppImage our dir is a per-run mount: record the image itself
            const QString image = eMule::AppConfig::appImagePath();
            eMule::AppConfig::writeUserCore({configDir,
                                             image.isEmpty() ? QCoreApplication::applicationFilePath() : image,
                                             QCoreApplication::applicationPid()});
        } else if (userLock.error() == QLockFile::LockFailedError) {
            qint64 holderPid = 0;
            (void)userLock.getLockInfo(&holderPid, nullptr, nullptr);
            return failStart(QStringLiteral("Another core (pid %1) is already running for this user "
                                            "with the config at %2. Close it first, or start this "
                                            "one with --config <dir>.")
                                 .arg(eMule::argStr(holderPid),
                                      eMule::argStr(QDir::toNativeSeparators(lastUserCore.configDir))));
        } else {
            eMule::logWarning(QStringLiteral("Cannot create the lock file %1; other installs "
                                             "may start a core of their own")
                                  .arg(QDir::toNativeSeparators(userLock.fileName())));
        }
    }

    // Seed bundled config data (webserver assets, template, nodes.dat)
    if (const auto seed = eMule::AppConfig::seedBundledData(configDir);
        seed.seeded || seed.refreshed || seed.conflicts || seed.pruned) {
        eMule::logInfo(QStringLiteral("Bundled data: %1 seeded, %2 refreshed, %3 kept with local "
                               "edits, %4 removed")
                    .arg(seed.seeded).arg(seed.refreshed).arg(seed.conflicts).arg(seed.pruned));
    }

    // Enable debug-level output per logging pref (verbose / kadVerboseLog /
    // serverVerboseLog / bt-, hoster-, ed3k-, usenet-, sharedFilesVerboseLog) so the corresponding logDebug()/logKad()/logServerVerbose()
    // lines reach the message handler and are forwarded to the GUI.
    eMule::DaemonApp::applyLogFilterRules();
    eMule::DaemonApp::applyLogFileSettings();

    eMule::logInfo(QStringLiteral("eMule Core Daemon starting..."));

    // First start wizard asked for an import of an eMule / aMule config dir: copy it
    // in first, so the identity import below finds its preferences.dat.
    (void)eMule::LegacyConfigImport::run(configDir, eMule::thePrefs);

    // MFC preferences.dat dropped into the config dir: take over its user hash
    // before anything reads ours. Logs its own outcome; a rejected file changes nothing.
    (void)eMule::LegacyIdentityImport::run(configDir, eMule::thePrefs);

    // Windows setup left a copy of itself next to the exe: share it from Incoming.
    // After the MFC import, which may have changed the Incoming dir. On the pool:
    // Incoming may be a NAS (#84); the share scan picks the file up once renamed.
    QThreadPool::globalInstance()->start(
        [staged = eMule::InstallerCopy::stagedDir(), configDir,
         incoming = eMule::thePrefs.incomingDir()] {
            (void)eMule::InstallerCopy::run(staged, configDir, incoming);
        });

    // The web UI answers each session in its own language through this. It
    // translates nothing outside a web request, so logs and IPC stay as they are.
    // Declared before the daemon so it outlives the web server.
    eMule::TranslationRouter translations(
        eMule::AppConfig::langCandidates(QCoreApplication::applicationDirPath()));
    QCoreApplication::installTranslator(&translations);

    // Both locks ours: a marker still there is the last core's, which never reached its exit
    const QString lastRun = lastRunNote(configDir);
    writeRunMarker(configDir);
    prefetchOwnImage();

    // A stuck event loop leaves its stack in crashes/ (report 20). Before start(): a slow core
    // start (the GUI waits for it) leaves a stack each limit, marked as the start
    std::optional<eMule::StallWatchdog> stallWatchdog;
    stallWatchdog.emplace(eMule::CrashHandler::crashDir(), eMule::StallWatchdog::kDefaultLimit,
                          std::chrono::seconds(eMule::thePrefs.stallSleepGapSecs()));
    stallWatchdog->setPhase(QStringLiteral("core start"));

    // Create and start daemon
    eMule::DaemonApp daemon;
    daemon.setTranslationRouter(&translations);
    daemon.setConnectHold(cli.holdConnect());
    daemon.setIpcPortOverride(ipcPort);
    daemon.setAutoUpdate(cli.autoUpdate(), cli.autoUpdateHours());
    if (!daemon.start()) {
        QFile::remove(runMarkerPath(configDir));
        eMule::logError(QStringLiteral("Failed to start daemon"));
        // IpcServer logged the reason already
        eMule::AppConfig::writeCoreStartFailure(
            configDir, daemon.startError().isEmpty() ? QStringLiteral("Failed to start daemon")
                                                     : daemon.startError());
        return 1;
    }

    // after start(): the GUI gets it with the first log sync
    if (!lastRun.isEmpty())
        eMule::logWarning(lastRun);

    eMule::logInfo(QStringLiteral("Daemon running. IPC listening on %1:%2")
                       .arg(eMule::argStr(ipcHost.isEmpty() ? QStringLiteral("127.0.0.1") : ipcHost),
                            eMule::argStr(ipcPort)));

    // was: the stall watchdog made here, after start()
    // the start ends with the loop's first turn (the deferred loads queued by start())
    QTimer::singleShot(0, &app, [&stallWatchdog] {
        if (stallWatchdog)
            stallWatchdog->setPhase({});
    });

    // Second half of the eMule / aMule import: unfinished downloads of the old temp dirs.
    // Moved, not copied: no disk doubled, and the old client cannot run the same download.
    if (const QStringList oldTemps = eMule::LegacyConfigImport::takePendingTempDirs(configDir);
        !oldTemps.isEmpty()) {
        // Listed on the pool, queued back on the core thread
        QThreadPool::globalInstance()->start([oldTemps] {
            std::vector<eMule::ConvertJob> jobs;
            for (const QString& dir : oldTemps) {
                eMule::logInfo(QStringLiteral("Importing unfinished downloads from %1").arg(dir));
                std::ranges::move(eMule::PartFileConvert::findJobs(dir, /*recursive=*/false, /*removeSource=*/true),
                                  std::back_inserter(jobs));
            }
            QMetaObject::invokeMethod(QCoreApplication::instance(), [jobs = std::move(jobs)] {
                eMule::PartFileConvert::addJobs(jobs);
                eMule::PartFileConvert::processQueue();
            });
        });
    }

    // Once, whoever gets there first: the event loop ending, or Windows ending the
    // session from inside it.
    bool stopped = false;
    const auto shutdownNow = [&daemon, &stopped, &stallWatchdog] {
        if (stopped)
            return;
        stopped = true;
        // was: stallWatchdog.reset() here. The teardown runs outside the loop: a stop step
        // that hangs (a thread blocked on a dead network mount) leaves a stack each limit.
        // Over BT's blocking 5 s resume wait: a normal stop leaves none; before kQuitDeadline
        const auto watchStop = [&stallWatchdog] {
            stallWatchdog.emplace(eMule::CrashHandler::crashDir(), kStopStallLimit,
                                  std::chrono::seconds(eMule::thePrefs.stallSleepGapSecs()));
            stallWatchdog->setPhase(QStringLiteral("core stop"));
        };
        watchStop();
        // BT's last writes: expected, and it logs what it waits for
        daemon.setDiskWaitHook([&stallWatchdog, watchStop](bool waiting) {
            if (waiting)
                stallWatchdog.reset();
            else
                watchStop();
        });
        armQuitDeadline();
        daemon.stop();
        stallWatchdog.reset();
        eMule::thePrefs.save();
    };
    eMule::WinShutdownHandler::install(shutdownNow);

#ifndef Q_OS_WIN
    // quit() before exec() does nothing
    const int result = s_signalQuit.load() ? 0 : QCoreApplication::exec();
#else
    const int result = QCoreApplication::exec();
#endif

    shutdownNow();
    eMule::WinShutdownHandler::finished();
    QFile::remove(runMarkerPath(configDir));   // a clean exit, a restart too

    if (eMule::DaemonApp::restartRequested()) {
        // The restarted core takes the locks again: same pid, or a new process
        if (userLockHolder && userLockHolder->isLocked())
            userLockHolder->unlock();
        coreLock.unlock();
        // The first-start hold belongs to the first start only
        QStringList args = QCoreApplication::arguments().mid(1);
        args.removeAll(QStringLiteral("--hold-connect"));
        const QString program = QCoreApplication::applicationFilePath();
        eMule::logInfo(QStringLiteral("Restarting daemon..."));
#ifdef Q_OS_WIN
        if (!QProcess::startDetached(program, args))
            eMule::logError(QStringLiteral("Restart failed: could not start %1").arg(program));
#else
        // Same process: keeps the PID, the terminal and a container's PID 1
        ::close(s_sigFd[0]);
        ::close(s_sigFd[1]);
        const QByteArray programBytes = QFile::encodeName(program);
        QList<QByteArray> argBytes{programBytes};
        for (const QString& arg : args)
            argBytes.append(arg.toLocal8Bit());
        std::vector<char*> argvNew;
        for (QByteArray& arg : argBytes)
            argvNew.push_back(arg.data());
        argvNew.push_back(nullptr);
        // The binary itself, not the launcher: it needs the bundled libs again
        eMule::reapplyBundleLibraryPath();
        ::execv(programBytes.constData(), argvNew.data());
        eMule::logError(QStringLiteral("Restart failed: could not start %1").arg(program));
        return 1;
#endif
    }

    if (daemon.leftThreads()) {
        // no destructor gives the locks back
        if (userLockHolder && userLockHolder->isLocked())
            userLockHolder->unlock();
        coreLock.unlock();
        exitLeavingThreads(result);
    }

    s_mainReturned.store(true);
    return result;
}
