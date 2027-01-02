#include "utils/Ed2kLinkImporter.h"
#include "utils/TooltipDelayStyle.h"
#include "pch.h"
#include <QApplication>
#include <algorithm>
#include <QDialog>
#include <QCborArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUrl>
#include <QFont>
#include <QHostAddress>
#include <QLibraryInfo>
#include <QLocale>
#include <QLoggingCategory>
#include <QMessageBox>
#include <QPainter>
#include <QPixmap>
#include <QElapsedTimer>
#include <QPointer>
#include <QProcess>
#include <QSocketNotifier>
#include <QSplashScreen>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTextStream>
#include <QTimer>
#include <QTranslator>

#include <chrono>
#include <future>
#include <thread>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

#ifndef Q_OS_WIN
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <sys/socket.h>
#include <sys/stat.h>
#include <climits>
#include <unistd.h>

static int s_sigFd[2];

static void unixSignalHandler(int)
{
    char a = 1;
    ::write(s_sigFd[1], &a, sizeof(a));
}
#endif

#include "app/AppConfig.h"
#include "app/AppIcon.h"
#include "app/CommandLineExec.h"
#include "app/CoreAttachment.h"
#include "app/CoreStartWatch.h"
#include "app/Ed2kSchemeHandler.h"
#include "app/ExternalLinkHandler.h"
#include "app/IpcClient.h"
#include "app/MainWindow.h"
#ifdef EMULE_HAVE_HOSTER_JD
#include "panels/HosterPanel.h"
#endif
#include "app/SingleInstance.h"
#include "app/UiState.h"
#include "utils/Appearance.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/ColumnTooltip.h"
#include "utils/FocusMarker.h"
#include "utils/SafeRemove.h"
#include "utils/PreviewLauncher.h"
#include "utils/MessageBoxButtonOrder.h"
#include "utils/SpinBoxWidth.h"
#include "utils/CountryFlags.h"
#include "utils/FileTypeIcons.h"
#include "utils/FileAssociation.h"
#include "utils/FileMissingNotice.h"
#include "utils/StatusBarNotifier.h"
#include "dialogs/CoreConnectDialog.h"
#include "controls/LogWidget.h"
#include "panels/IrcPanel.h"
#include "panels/KadPanel.h"
#include "panels/MessagesPanel.h"
#include "utils/NotifierText.h"
#include "panels/SearchPanel.h"
#include "panels/ServerPanel.h"
#include "panels/SharedFilesPanel.h"
#include "panels/StatisticsPanel.h"
#include "panels/TransferPanel.h"
#ifdef EMULE_HAVE_BITTORRENT
#include "panels/TorrentPanel.h"
#endif
#include "panels/UsenetPanel.h"
#include "media/FfmpegLog.h"
#include "prefs/Preferences.h"
#include "utils/BundleEnvironment.h"
#include "utils/CrashHandler.h"
#include "utils/StallWatchdog.h"
#include "utils/Log.h"
#include "utils/OpenLocalPath.h"
#include "utils/ModalHost.h"

#include "IpcMessage.h"
#include "utils/ArgStr.h"
#include "utils/DateTimeFormat.h"

namespace {

/// Binary of the user's running core of another install, whose profile this GUI took
/// over. Started again from there, so it finds that profile without --config.
QString s_attachedCoreProgram;

/// The attached core's own binary, else the one next to the GUI; empty when neither exists.
QString bundledDaemonPath()
{
    if (!s_attachedCoreProgram.isEmpty() && QFileInfo::exists(s_attachedCoreProgram))
        return s_attachedCoreProgram;

    // AppImage: the core runs as its own instance of the image, with its own
    // mount, so it keeps its files once the GUI quits and unmounts ours
    if (const QString image = eMule::AppConfig::appImagePath(); !image.isEmpty())
        return image;

    const QString appDir = QCoreApplication::applicationDirPath();
    for (const QString& name : {QStringLiteral("/emulecored"),
#ifdef Q_OS_WIN
                                QStringLiteral("/emulecored.exe"),
#endif
         }) {
        if (const QString path = appDir + name; QFileInfo::exists(path))
            return path;
    }
    return {};
}

/// Splash art (scripts/generate_splash.py) + version/copyright in its empty bottom strip,
/// like MFC CSplashScreen::OnPaint. QPixmap picks Splash@2x/@3x on HiDPI; logical 350x300.
QPixmap splashPixmap()
{
    QPixmap pm(QStringLiteral(":/images/Splash.png"));
    if (pm.isNull()) {
        eMule::logWarning(QStringLiteral("Splash image :/images/Splash.png not found"));
        return pm;
    }

    const QRect area(0, 0, qRound(pm.width() / pm.devicePixelRatio()),
                     qRound(pm.height() / pm.devicePixelRatio()));
    QPainter p(&pm);
    p.setRenderHint(QPainter::TextAntialiasing);
    p.setPen(QColor(0x8f, 0xa3, 0xb8));

    QFont font(QStringLiteral("Arial"));
    font.setPixelSize(11);
    p.setFont(font);
    p.drawText(QRect(0, 266, area.width(), 16), Qt::AlignHCenter | Qt::AlignVCenter,
               QStringLiteral("eMule Qt v%1").arg(eMule::kAppVersion));

    font.setPixelSize(8);
    p.setFont(font);
    p.setOpacity(0.7);
    p.drawText(QRect(0, 283, area.width(), 12), Qt::AlignHCenter | Qt::AlignVCenter,
               QStringLiteral("Copyright (C) 2002-2026 eMule Qt team (GPL v2)"));
    return pm;
}

/// Splash with one status line (what starts or stops) in the free space under the logo text
class StatusSplash : public QSplashScreen {
public:
    StatusSplash() : QSplashScreen(splashPixmap()) {}

    /// Painted now: the caller may block (shutdown wait) before the loop turns again
    void setStatus(const QString& text)
    {
        if (text == m_status)
            return;
        m_status = text;
        eMule::logInfo(QStringLiteral("Splash: %1").arg(text));
        repaint();
    }

protected:
    void drawContents(QPainter* painter) override
    {
        if (m_status.isEmpty())
            return;
        QFont font(QStringLiteral("Arial"));
        font.setPixelSize(11);
        painter->setFont(font);
        painter->setPen(QColor(0xc8, 0xd4, 0xe0));
        const QRect box(22, 200, 200, 16);
        painter->drawText(box, Qt::AlignLeft | Qt::AlignVCenter,
                          QFontMetrics(font).elidedText(m_status, Qt::ElideRight, box.width()));
    }

private:
    QString m_status;
};

/// Splash text for a core stop step (IpcClient::coreStopping), empty for an unknown one
QString stopStageText(const QString& stage)
{
    static const std::pair<const char*, const char*> kStages[] = {
        {"begin",  QT_TRANSLATE_NOOP("Splash", "Stopping services...")},
        {"ed3k",   QT_TRANSLATE_NOOP("Splash", "Stopping ed3k and file hosters...")},
        {"usenet", QT_TRANSLATE_NOOP("Splash", "Stopping Usenet...")},
        {"bt",     QT_TRANSLATE_NOOP("Splash", "Saving BitTorrent state...")},
        {"ed2k",   QT_TRANSLATE_NOOP("Splash", "Saving eD2K and Kad...")},
        {"files",  QT_TRANSLATE_NOOP("Splash", "Writing files...")},
    };
    for (const auto& [id, text] : kStages) {
        if (stage == QLatin1StringView(id))
            return QCoreApplication::translate("Splash", text);
    }
    return {};
}

/// Splash text for where the core start is; empty: nothing new to say
QString coreLinkText(const eMule::IpcClient& ipc)
{
    using Link = eMule::IpcClient::CoreLink;
    switch (ipc.coreLink()) {
    case Link::Starting:
        return QCoreApplication::translate("Splash", "Starting the core...");
    case Link::Connecting:
    case Link::Handshaking:
        return QCoreApplication::translate("Splash", "Connecting to the core...");
    case Link::Loading: {
        // CoreSession's load stages; none yet: the IP filter, its first
        static const std::pair<const char*, const char*> kStages[] = {
            {"",             QT_TRANSLATE_NOOP("Splash", "Loading the IP filter...")},
            {"credits",      QT_TRANSLATE_NOOP("Splash", "Loading client credits...")},
            {"known-files",  QT_TRANSLATE_NOOP("Splash", "Loading known files...")},
            {"shared-files", QT_TRANSLATE_NOOP("Splash", "Loading shared files...")},
            {"part-files",   QT_TRANSLATE_NOOP("Splash", "Loading downloads...")},
            {"network",      QT_TRANSLATE_NOOP("Splash", "Starting networks...")},
        };
        for (const auto& [id, text] : kStages) {
            if (ipc.loadStage() == QLatin1StringView(id))
                return QCoreApplication::translate("Splash", text);
        }
        return {};
    }
    case Link::Ready:
        return QCoreApplication::translate("Splash", "Loading lists...");
    default:
        return {};
    }
}

/// Keeps the splash past the main window while the first core connect is pending.
/// Gone once the core has loaded, on a failure that is no core still launching, under any modal
/// dialog (connect/start-problem), on a click, or after kSplashMaxMs.
/// Connect/failure/no-core closes wait until minShownMs since the splash went up.
/// ipc null: IPC off, nothing to wait for.
void holdSplashForFirstConnect(StatusSplash* splash, const QElapsedTimer& shown, int minShownMs,
                               eMule::IpcClient* ipc)
{
    if (!splash)
        return;
    constexpr int kSplashMaxMs = 10'000;
    constexpr int kSplashPollMs = 100;

    QPointer<StatusSplash> guard(splash);
    auto elapsed = std::make_shared<QElapsedTimer>();
    elapsed->start();
    auto closed = std::make_shared<bool>(false);   // poll may fire once more before deleteLater
    auto pending = std::make_shared<const char*>(nullptr);   // close held for the minimum
    const auto close = [guard, elapsed, shown, closed](const char* why) {
        if (!guard || std::exchange(*closed, true))
            return;
        const QPixmap pm = guard->pixmap();
        eMule::logInfo(QStringLiteral("Splash %1x%2 @%3x closed %4 ms after main window, %5 ms shown (%6)")
                           .arg(pm.width()).arg(pm.height()).arg(pm.devicePixelRatio())
                           .arg(elapsed->elapsed()).arg(shown.elapsed()).arg(QLatin1StringView(why)));
        guard->close();
        guard->deleteLater();
    };
    // Ready closes: held until the splash was up minShownMs
    const auto done = [shown, minShownMs, pending, close](const char* why) {
        if (shown.hasExpired(minShownMs))
            close(why);
        else if (!*pending)
            *pending = why;
    };

    if (ipc) {
        // Context = splash: every connection goes with it. The core's start and load
        // steps as the link reports them
        splash->setStatus(QCoreApplication::translate("Splash", "Starting the core..."));
        QObject::connect(ipc, &eMule::IpcClient::coreLinkChanged, splash, [ipc, guard, done] {
            if (guard) {
                if (const QString text = coreLinkText(*ipc); !text.isEmpty())
                    guard->setStatus(text);
            }
            if (ipc->coreLink() == eMule::IpcClient::CoreLink::Ready)
                done("core loaded");
        });
        if (ipc->coreLink() == eMule::IpcClient::CoreLink::Ready)
            done("core loaded");
        QObject::connect(ipc, &eMule::IpcClient::connectionFailed, splash, [ipc, done] {
            if (!ipc->daemonStarting())
                done("connect failed");   // a dialog or the offline state follows
        });
    } else {
        done("no core connect");
        if (*closed)
            return;
    }
    auto* poll = new QTimer(splash);
    QObject::connect(poll, &QTimer::timeout, splash, [guard, elapsed, shown, minShownMs, pending, close] {
        if (!guard || !guard->isVisible())
            close("clicked");   // QSplashScreen hides itself on a click
        else if (QApplication::activeModalWidget())
            close("dialog");    // never cover a dialog, minimum or not
        else if (*pending && shown.hasExpired(minShownMs))
            close(*pending);
        else if (elapsed->hasExpired(kSplashMaxMs))
            close("timeout");
    });
    poll->start(kSplashPollMs);
}

/// Resolve the daemon binary path.
/// Priority: 1) "local" = assume daemon is running  2) explicit path
/// 3) the attached core's own binary  4) next to GUI binary.
QString resolveDaemonPath()
{
    QString path = eMule::thePrefs.ipcDaemonPath();

    // "local" means connect to localhost without binary discovery
    if (path == QStringLiteral("local"))
        return path;

    if (!path.isEmpty() && QFileInfo::exists(path))
        return path;

    return bundledDaemonPath();
}

/// Nothing listens on the local IPC port, so no core is running. A bind probe, as
/// the daemon's own: a connect would show up there as a client.
bool ipcPortFree(const QString& host, uint16_t port)
{
    QTcpServer probe;
    return probe.listen(eMule::Preferences::ipcBindAddressOf(host), port);
}

/// This profile's core is not running, but another program holds its ports. A new
/// --config starts on the default IPC port, so connecting would show the other
/// profile's core (issue #49); a copied profile shares the TCP/UDP ports too. Moves
/// each taken one to a free port and saves it, so the core started next reads the same.
/// TCP/UDP/BitTorrent only on @p firstStart: later they may be forwarded on the router.
void claimFreePorts(const QString& configDir, bool firstStart)
{
    using eMule::Preferences;
    if (eMule::AppConfig::coreRunningFor(configDir)) {
        // Ours holds them; it may have moved off a reserved IPC port since we loaded
        const uint16_t saved = eMule::Preferences::savedIpcPort(eMule::thePrefs.filePath());
        if (saved != 0 && saved != eMule::thePrefs.ipcPort()) {
            eMule::logInfo(QStringLiteral("The core moved its IPC port to %1").arg(saved));
            eMule::thePrefs.setIpcPort(saved);
        }
        return;
    }
    bool changed = false;

    const QString host = eMule::thePrefs.ipcListenAddress();
    if (const uint16_t taken = eMule::thePrefs.ipcPort(); !ipcPortFree(host, taken)) {
        const QList<uint16_t> ownPorts{eMule::thePrefs.port(), eMule::thePrefs.udpPort(),
                                       eMule::thePrefs.webServerPort(), eMule::thePrefs.btListenPort()};
        // Windows reserved ranges come in blocks of 100: past them, then random
        const bool reserved = Preferences::ipcPortReserved(host, taken);
        const QString why = reserved ? QStringLiteral("reserved by the system")
                                     : QStringLiteral("taken by another program");
        if (const uint16_t freePort = Preferences::freeIpcPort(host, taken, ownPorts); freePort != 0) {
            eMule::logInfo(QStringLiteral("IPC port %1 is %2, using %3").arg(eMule::argStr(taken), eMule::argStr(why), eMule::argStr(freePort)));
            eMule::thePrefs.setIpcPort(freePort);
            changed = true;
        } else {
            eMule::logWarning(QStringLiteral("IPC port %1 is %2, and no free port found")
                                  .arg(taken).arg(why));
        }
    }

    if (const uint16_t taken = eMule::thePrefs.port();
        firstStart && !Preferences::tcpPortFree(taken)) {
        const uint16_t freePort = Preferences::randomTCPPort();
        eMule::logWarning(QStringLiteral("TCP port %1 is taken by another program, using %2")
                              .arg(taken).arg(freePort));
        eMule::thePrefs.setPort(freePort);
        changed = true;
    }
    // 0 = UDP off
    if (const uint16_t taken = eMule::thePrefs.udpPort();
        firstStart && taken != 0 && !Preferences::udpPortFree(taken)) {
        const uint16_t freePort = Preferences::randomUDPPort();
        eMule::logWarning(QStringLiteral("UDP port %1 is taken by another program, using %2")
                              .arg(taken).arg(freePort));
        eMule::thePrefs.setUdpPort(freePort);
        changed = true;
    }
    // BT listens on TCP and UDP alike; stay off the ports above
    if (const uint16_t taken = eMule::thePrefs.btListenPort();
        firstStart && (!Preferences::tcpPortFree(taken) || !Preferences::udpPortFree(taken))) {
        const QList<uint16_t> ownPorts{eMule::thePrefs.port(), eMule::thePrefs.udpPort(),
                                       eMule::thePrefs.webServerPort(), eMule::thePrefs.ipcPort()};
        const uint16_t freePort = Preferences::randomPort([&ownPorts](uint16_t port) {
            return !ownPorts.contains(port) && Preferences::tcpPortFree(port)
                   && Preferences::udpPortFree(port);
        });
        eMule::logWarning(QStringLiteral("BitTorrent port %1 is taken by another program, using %2")
                              .arg(taken).arg(freePort));
        eMule::thePrefs.setBtListenPort(freePort);
        changed = true;
    }

    if (changed)
        eMule::thePrefs.save();
}

#if !defined(Q_OS_MACOS) && !defined(Q_OS_WIN)
/// A terminal emulator and the arguments that make it run the command after them.
struct Terminal {
    QString program;
    QStringList args;
};

/// The user's terminal: $TERMINAL, then Debian's x-terminal-emulator, then the
/// common desktop ones. Each takes the command its own way.
std::optional<Terminal> findTerminal()
{
    static const QList<std::pair<QString, QStringList>> known = {
        {QStringLiteral("x-terminal-emulator"), {QStringLiteral("-e")}},
        {QStringLiteral("gnome-terminal"),      {QStringLiteral("--")}},
        {QStringLiteral("kgx"),                 {QStringLiteral("--")}},
        {QStringLiteral("ptyxis"),              {QStringLiteral("--")}},
        {QStringLiteral("konsole"),             {QStringLiteral("-e")}},
        {QStringLiteral("xfce4-terminal"),      {QStringLiteral("-x")}},
        {QStringLiteral("mate-terminal"),       {QStringLiteral("-x")}},
        {QStringLiteral("lxterminal"),          {QStringLiteral("-e")}},
        {QStringLiteral("tilix"),               {QStringLiteral("-e")}},
        {QStringLiteral("terminator"),          {QStringLiteral("-x")}},
        {QStringLiteral("kitty"),               {}},
        {QStringLiteral("wezterm"),             {QStringLiteral("start"), QStringLiteral("--")}},
        {QStringLiteral("alacritty"),           {QStringLiteral("-e")}},
        {QStringLiteral("foot"),                {}},
        {QStringLiteral("xterm"),               {QStringLiteral("-e")}},
    };

    // $TERMINAL is a bare program name or path; -e is the common convention
    if (const QString env = qEnvironmentVariable("TERMINAL").trimmed(); !env.isEmpty()) {
        if (const QString path = QStandardPaths::findExecutable(env); !path.isEmpty()) {
            const QString name = QFileInfo(path).fileName();
            for (const auto& [program, args] : known) {
                if (program == name)
                    return Terminal{path, args};
            }
            return Terminal{path, {QStringLiteral("-e")}};
        }
    }
    for (const auto& [program, args] : known) {
        if (const QString path = QStandardPaths::findExecutable(program); !path.isEmpty())
            return Terminal{path, args};
    }
    return std::nullopt;
}
#endif

/// Setup or the uninstaller runs: it stops the core to replace its files, so a core
/// started now would hold them open again (#157). Mutex names as in emuleqt.iss.
bool installerRunning()
{
#ifdef Q_OS_WIN
    for (const wchar_t* name : {L"eMuleQtSetupRunning", L"Global\\eMuleQtSetupRunning"}) {
        if (HANDLE m = ::OpenMutexW(SYNCHRONIZE, FALSE, name)) {
            ::CloseHandle(m);
            return true;
        }
        // made by an elevated setup: exists, only not ours to open
        if (::GetLastError() == ERROR_ACCESS_DENIED)
            return true;
    }
#endif
    return false;
}

#ifdef Q_OS_LINUX
/// A process runs a binary from inside @p dir (only ours are visible to check)
bool dirInUse(const QString& dir)
{
    const QString prefix = dir + QLatin1Char('/');
    for (const QString& pid : QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!pid.front().isDigit())
            continue;
        if (QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid)).startsWith(prefix))
            return true;
        // Under Rosetta/QEMU exe is the emulator: the first mapping is the binary
        QFile maps(QStringLiteral("/proc/%1/maps").arg(pid));
        if (maps.open(QIODevice::ReadOnly) && QFile::decodeName(maps.readLine()).contains(prefix))
            return true;
    }
    return false;
}

/// Mirror the tree @p from at @p to: hard links (no extra disk), copies where
/// linking fails, symlinks as symlinks
bool mirrorTree(const QByteArray& from, const QByteArray& to)
{
    struct stat st{};
    if (::lstat(from.constData(), &st) != 0)
        return false;
    if (S_ISLNK(st.st_mode)) {
        char buf[PATH_MAX];
        const ssize_t n = ::readlink(from.constData(), buf, sizeof(buf) - 1);
        if (n <= 0)
            return false;
        buf[n] = '\0';
        return ::symlink(buf, to.constData()) == 0;
    }
    if (S_ISREG(st.st_mode)) {
        return ::link(from.constData(), to.constData()) == 0
            || QFile::copy(QFile::decodeName(from), QFile::decodeName(to));
    }
    if (!S_ISDIR(st.st_mode))
        return true;   // nothing else in an image
    if (::mkdir(to.constData(), (st.st_mode & 0777) | 0700) != 0)
        return false;
    const QDir dir(QFile::decodeName(from));
    for (const QString& name : dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        const QByteArray sub = '/' + QFile::encodeName(name);
        if (!mirrorTree(from + sub, to + sub))
            return false;
    }
    return true;
}

/// Leftover image dirs in @p base (the runtime never removes an extraction: musl
/// nftw with 0 fds is a no-op): ours, not @p keep, not running, not just written
void sweepImageDirs(const QString& base, const QString& keep)
{
    const QDateTime settled = QDateTime::currentDateTime().addSecs(-600);
    for (const QFileInfo& fi : QDir(base).entryInfoList({QStringLiteral("appimage_extracted_*")},
                                                       QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
        const QString path = fi.absoluteFilePath();
        if (fi.fileName() == keep || fi.ownerId() != ::getuid()
            || !QFile::exists(path + QStringLiteral("/emulecored"))
            || !QFile::exists(path + QStringLiteral("/emuleqt.desktop"))
            || fi.lastModified() > settled
            || QFileInfo(path + QStringLiteral("/lib")).lastModified() > settled
            || dirInUse(path))
            continue;
        eMule::logInfo(QStringLiteral("Removing leftover AppImage extraction %1").arg(path));
        eMule::removeDirTree(path);
    }
}

/// Image run extract-and-run: the core's own copy of our extraction, so no exit
/// of ours deletes its files. Hard links, so no second ~250 MB on disk. The core
/// starts from it directly, no runtime in between: its pid is the one we start.
/// Empty on failure.
QString appImageCoreDir()
{
    const QString ours = QDir(QCoreApplication::applicationDirPath()).dirName();
    sweepImageDirs(QFileInfo(QCoreApplication::applicationDirPath()).absolutePath(), ours);

    // One per user + profile (one core each), reused. Ours and 0700: nobody else
    // can plant files for the core to run.
    const QByteArray key = QCryptographicHash::hash(eMule::AppConfig::configDir().toUtf8(),
                                                    QCryptographicHash::Md5).toHex().left(8);
    const QString base = QDir::tempPath() + QStringLiteral("/emuleqt-core-%1-%2")
                                                .arg(eMule::argStr(::getuid()), QLatin1StringView(key));
    const QByteArray native = QFile::encodeName(base);
    struct stat st{};
    if ((::mkdir(native.constData(), 0700) != 0 && errno != EEXIST)
        || ::lstat(native.constData(), &st) != 0 || !S_ISDIR(st.st_mode)
        || st.st_uid != ::getuid() || (st.st_mode & 077) != 0) {
        eMule::logWarning(QStringLiteral("Unusable core temp dir %1").arg(base));
        return {};
    }
    sweepImageDirs(base, ours);

    // Same image, same files. Relinked once our extraction was made anew (other
    // inodes, the disk held twice) unless a core runs from it.
    const QString dir = base + QLatin1Char('/') + ours;
    if (QFileInfo(dir + QStringLiteral("/emulecored")).isExecutable()) {
        const QString self = QFileInfo(QCoreApplication::applicationFilePath()).fileName();
        struct stat a{}, b{};
        if ((::stat(QFile::encodeName(QCoreApplication::applicationFilePath()).constData(), &a) == 0
             && ::stat(QFile::encodeName(dir + QLatin1Char('/') + self).constData(), &b) == 0
             && a.st_ino == b.st_ino && a.st_dev == b.st_dev)
            || dirInUse(dir))
            return dir;
    }
    // Built aside, renamed in place: a half copy is never started
    const QString part = base + QStringLiteral("/.partial");
    if (QFileInfo::exists(part))
        eMule::removeDirTree(part);
    if (QFileInfo::exists(dir))
        eMule::removeDirTree(dir);
    if (!mirrorTree(QFile::encodeName(QCoreApplication::applicationDirPath()), QFile::encodeName(part))
        || ::rename(QFile::encodeName(part).constData(), QFile::encodeName(dir).constData()) != 0) {
        eMule::logWarning(QStringLiteral("Could not copy the AppImage extraction to %1").arg(dir));
        eMule::removeDirTree(part);
        return {};
    }
    return dir;
}
#endif

/// Try to start the daemon process. Returns true if launched.
/// @param holdConnect the first start wizard is about to run: the core must not
///        auto-connect before the ports are chosen.
/// @param pid the core's process id, 0 where it is not known (started in a console).
bool launchDaemon(const QString& daemonPath, bool holdConnect, qint64& pid)
{
    pid = 0;
    if (daemonPath.isEmpty())
        return false;
    if (installerRunning()) {
        eMule::logWarning(QStringLiteral("Setup is running, core not started: %1").arg(daemonPath));
        return false;
    }

    eMule::logInfo(QStringLiteral("Launching daemon: %1").arg(daemonPath));

    QString program = daemonPath;
    QStringList daemonArgs;
    if (eMule::AppConfig::isAppImageFile(daemonPath)) {
#ifdef Q_OS_LINUX
        // $APPIMAGE is inherited, so the core still knows its image
        if (eMule::AppConfig::appImageExtracted()) {
            if (const QString dir = appImageCoreDir(); !dir.isEmpty())
                program = dir + QStringLiteral("/emulecored");
        }
#endif
        if (program == daemonPath)
            daemonArgs << eMule::AppConfig::kAppImageCoreArg;
    }
    // Our --config goes along, or the two would read different preferences.yml
    // files -- different ipc ports included. Absolute: a terminal starts elsewhere.
    if (const QString dir = eMule::AppConfig::configDirOverride(); !dir.isEmpty())
        daemonArgs << QStringLiteral("--config") << QDir(dir).absolutePath();
    if (holdConnect)
        daemonArgs << QStringLiteral("--hold-connect");
    // A quiet console asked for here holds for the core it starts too
    if (const int level = eMule::consoleLogLevel(); level < eMule::kConsoleLogLevelAll)
        daemonArgs << QStringLiteral("--log-level") << QString::number(level);

    if (eMule::thePrefs.startCoreWithConsole()) {
#if defined(Q_OS_MACOS)
        // Quoted for the shell, then escaped for the AppleScript string around it
        QStringList words;
        for (const QString& word : QStringList{program} + daemonArgs)
            words << QLatin1Char('\'') + QString(word).replace(QLatin1Char('\''), QStringLiteral("'\\''"))
                         + QLatin1Char('\'');
        QString command = words.join(QLatin1Char(' '));
        command.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
        command.replace(QLatin1Char('"'), QStringLiteral("\\\""));
        const QString script = QStringLiteral("tell application \"Terminal\" to do script \"%1\"")
                                   .arg(command);
        return QProcess::startDetached(QStringLiteral("osascript"), {QStringLiteral("-e"), script});
#elif defined(Q_OS_WIN)
        // cmd strips the first and the last quote of what follows /k: an outer pair for
        // that, or "C:\Program Files\..." "--config" "..." falls apart. Paths hold no quote
        QStringList words;
        for (const QString& word : QStringList{QDir::toNativeSeparators(program)} + daemonArgs)
            words << QLatin1Char('"') + word + QLatin1Char('"');
        QProcess console;
        console.setProgram(QStringLiteral("cmd"));
        console.setNativeArguments(QStringLiteral("/s /k \"") + words.join(QLatin1Char(' ')) + QLatin1Char('"'));
        return console.startDetached();
#else
        // No xterm on most desktops (issue #32): the desktop's own terminal, and
        // a plain start when there is none or it will not run
        if (const auto terminal = findTerminal()) {
            if (QProcess::startDetached(terminal->program,
                                        terminal->args + QStringList{program} + daemonArgs))
                return true;
            eMule::logWarning(QStringLiteral("Could not start the core in %1, starting it without console")
                                  .arg(terminal->program));
        } else {
            eMule::logWarning(QStringLiteral("No terminal found for \"Start core with console\", "
                                             "starting the core without console"));
        }
#endif
    }

    // Launchers exec, and so does the FUSE runtime: the core's own pid. Only the
    // shared extract-and-run fallback forks it: replaced by corePid on connect
    return QProcess::startDetached(program, daemonArgs, QString(), &pid);
}

/// The process still runs. A core that died on start never opens its port, and
/// waiting out the start grace for it tells the user nothing.
bool processAlive(qint64 pid)
{
#ifdef Q_OS_WIN
    const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                         static_cast<DWORD>(pid));
    if (!process)
        return false;
    DWORD exitCode = 0;
    const bool alive = ::GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
    ::CloseHandle(process);
    return alive;
#else
    // Signal 0 only checks; EPERM means it exists but is not ours to signal
    return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

/// Quit with no Confirm Exit box (a signal, a core update). Quitting from inside a
/// modal loop crashes AppKit: close the boxes, then quit once their loops returned.
void quitWithoutPrompt()
{
    eMule::MainWindow::quitWithoutPrompt();
    for (QWidget* w : QApplication::topLevelWidgets()) {
        if (auto* dlg = qobject_cast<QDialog*>(w); dlg && dlg->isVisible())
            dlg->reject();
    }
    QTimer::singleShot(0, qApp, &QCoreApplication::quit);
}

/// Ask core @p pid to stop gracefully, without IPC. False when it cannot be told.
bool stopCoreProcess(qint64 pid)
{
#ifndef Q_OS_WIN
    // The core turns SIGTERM into a graceful stop
    return ::kill(static_cast<pid_t>(pid), SIGTERM) == 0;
#else
    // Windows has no SIGTERM: WM_CLOSE to the core's hidden window does the same
    // (daemon WinShutdownHandler, whose kWindowClass this must match)
    constexpr wchar_t kCoreWindowClass[] = L"eMuleQtCoreShutdownWindow";
    HWND window = nullptr;
    while ((window = ::FindWindowExW(nullptr, window, kCoreWindowClass, nullptr)) != nullptr) {
        DWORD owner = 0;
        ::GetWindowThreadProcessId(window, &owner);
        if (owner == static_cast<DWORD>(pid))
            return ::PostMessageW(window, WM_CLOSE, 0, 0) != 0;
    }
    return false;
#endif
}

/// Stop a core we started and cannot reach over IPC: busy enough to miss a
/// keepalive, it would otherwise outlive the GUI and greet the next one already
/// connected. The port still being held tells it from a core that is gone.
void terminateUnreachableDaemon(qint64 pid, bool launchedByUs, const QString& configDir)
{
    // The profile's lock names its core for sure, also one started in a console
    if (const qint64 holder = eMule::AppConfig::corePidFor(configDir); holder > 0) {
        pid = holder;
    } else {
        if (pid <= 0)
            return;
        // A free port: no core, or ours still loading before it listens (#129).
        // Only then is the pid known to be a core and not a reused one.
        if (ipcPortFree(eMule::thePrefs.ipcListenAddress(), eMule::thePrefs.ipcPort())
            && !(launchedByUs && processAlive(pid)))
            return;
    }
    if (stopCoreProcess(pid))
        eMule::logInfo(QStringLiteral("Core not reachable, asked it to stop (pid %1)").arg(pid));
    else
        eMule::logWarning(QStringLiteral("Core not reachable at exit, left running (pid %1)").arg(pid));
}

/// Holds the app's quit while the attached core stops: the main window closes, the
/// splash names the core's stop steps (IPC: a remote core too), and the quit goes on
/// once its connection ends, and a local core's process with it.
/// On the normal loop: on macOS aboutToQuit runs inside AppKit's terminate, which
/// exit()s as soon as a window shows there.
class CoreShutdownGate : public QObject {
public:
    struct Hooks {
        std::function<bool()> coreToStop;     ///< a quit now stops the connected core and waits
        std::function<qint64()> localPid;     ///< its process when local, else 0
        std::function<void()> stopCore;       ///< sends the stop request, returns at once
    };

    CoreShutdownGate(QWidget* window, eMule::IpcClient* ipc, Hooks hooks)
        : QObject(ipc), m_window(window), m_ipc(ipc), m_hooks(std::move(hooks))
    {
        m_poll.setInterval(kPollMs);
        connect(&m_poll, &QTimer::timeout, this, &CoreShutdownGate::poll);
        qApp->installEventFilter(this);
    }

    /// The core was asked to stop here: aboutToQuit has nothing left to do for it
    [[nodiscard]] bool handled() const { return m_begun; }

protected:
    /// Nothing but a decision here: inside AppKit's terminate a window shown or a
    /// queued quit run (repaint flushes posted events) is a nested terminate → exit()
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (watched != qApp || event->type() != QEvent::Quit || m_released)
            return false;
        if (!m_starting && !m_begun) {
            if (!m_hooks.coreToStop())
                return false;
            m_starting = true;
            QTimer::singleShot(0, this, &CoreShutdownGate::begin);
        }
        event->ignore();   // also closeEvent's own queued quit, or a repeat
        return true;
    }

private:
    void begin()
    {
        m_starting = false;
        if (!m_hooks.coreToStop()) {
            release();   // gone or detached meanwhile: a plain quit
            return;
        }
        // As a plain quit would: Confirm Exit, window state saved. Hidden too (tray):
        // closeEvent shows it to ask, so the box comes before the splash, never after
        if (m_window && !eMule::MainWindow::exitConfirmed()) {
            m_window->close();
            if (m_window->isVisible())
                return;   // answered No
        }
        m_begun = true;
        m_pid = m_hooks.localPid();
        m_waited.start();
        m_splash = std::make_unique<StatusSplash>();
        m_splash->setStatus(QCoreApplication::translate("Splash", "Shutting down..."));
        m_splash->show();
        connect(m_ipc, &eMule::IpcClient::coreStopping, this, [this](const QString& stage) {
            if (const QString text = stopStageText(stage); !text.isEmpty())
                m_splash->setStatus(text);
        });
        connect(m_ipc, &eMule::IpcClient::coreStopped, this, [this] {
            if (!m_disconnected.isValid())
                m_disconnected.start();
        });
        // Once the splash is up
        QTimer::singleShot(50, this, [this] {
            m_hooks.stopCore();
            m_poll.start();
        });
    }

    void release()
    {
        m_released = true;
        QCoreApplication::quit();
    }

    void poll()
    {
        // The connection ends with the core's IPC server, its last step; the process right after
        const bool gone = m_disconnected.isValid()
                          && (m_pid <= 0 || !processAlive(m_pid) || m_disconnected.hasExpired(kExitAfterIpcMs));
        if (!gone && !m_waited.hasExpired(kGiveUpMs)) {
            if (!m_splash->isVisible())
                m_splash->show();   // a click hides it
            return;
        }
        if (gone)
            eMule::logInfo(QStringLiteral("Core stopped after %1 ms").arg(m_waited.elapsed()));
        else
            eMule::logWarning(QStringLiteral("Core still stopping after %1 s, GUI exits").arg(kGiveUpMs / 1000));
        m_poll.stop();
        m_splash->close();
        release();
    }

    /// Past the core's own 90 s quit deadline, when it is killed anyway
    static constexpr int kGiveUpMs = 95'000;
    /// A local core's process past its IPC end: stats and prefs saved
    static constexpr int kExitAfterIpcMs = 10'000;
    static constexpr int kPollMs = 100;
    QPointer<QWidget> m_window;
    eMule::IpcClient* m_ipc;
    Hooks m_hooks;
    qint64 m_pid = 0;
    bool m_starting = false;   ///< begin() queued
    bool m_begun = false;
    bool m_released = false;
    std::unique_ptr<StatusSplash> m_splash;
    QElapsedTimer m_waited;
    QElapsedTimer m_disconnected;   ///< coreStopped()
    QTimer m_poll;
};

} // anonymous namespace

int main(int argc, char* argv[])
{
    // Before anything is started from here: the core, xdg-open, a video player
    eMule::restoreSystemLibraryPath();

    QApplication app(argc, argv);

    // Before anything can log: scripts/debug-gui.sh runs the daemon and the GUI
    // into one terminal, so every console line needs a time and a process tag.
    eMule::installConsoleMessagePattern(QStringLiteral("gui"));
    // A terminal that stops reading must not stall the caller
    eMule::installAsyncConsole();
    // --log-level / EMULE_LOG_LEVEL: quiets the console only (#139), wraps Qt's own
    // console output, so it goes before the file and log-tab handlers
    eMule::installConsoleLogFilter(eMule::consoleLogLevelFromArgs(app.arguments()));
    // Installed here, not in LogWidget, so the file also captures the lines
    // emitted before the window exists. The sink stays closed until
    // LogWidget::applyLogFileSettings() below opens it.
    eMule::installLogFileMessageHandler();
    QLoggingCategory::setFilterRules(QLatin1StringView(eMule::kQuietMediaLogRule));

#ifdef Q_OS_LINUX
    // Shown as the tray item's name (StatusNotifierItem Id/Title, issue #38)
    QApplication::setApplicationName(QStringLiteral("eMuleQt"));
#else
    QApplication::setApplicationName(QStringLiteral("eMule Qt"));
#endif
    QApplication::setApplicationVersion(eMule::kAppVersion);
    QApplication::setOrganizationName(QStringLiteral("eMule"));
    app.setWindowIcon(eMule::appIcon());
#ifdef Q_OS_LINUX
    // Wayland has no per-window icon: the compositor looks up <app id>.desktop.
    QGuiApplication::setDesktopFileName(QLatin1String(eMule::gui::FileAssociation::kDesktopId));
#endif

    // Before anything spins the event loop. On macOS a browser click on an ed2k:// link
    // launches us and the Apple Event follows within moments, so it can land during the
    // splash screen's processEvents() below — long before there is a MainWindow, an
    // IpcClient or a daemon. The handler queues what it cannot act on yet; installing it
    // any later means a cold start from a link click silently does nothing.
    eMule::ExternalLinkHandler linkHandler;
    app.installEventFilter(&linkHandler);

#ifndef Q_OS_WIN
    // Self-pipe trick: convert SIGTERM/SIGINT/SIGHUP into Qt events for graceful shutdown
    std::signal(SIGPIPE, SIG_IGN);
    ::socketpair(AF_UNIX, SOCK_STREAM, 0, s_sigFd);
    QSocketNotifier sigNotifier(s_sigFd[0], QSocketNotifier::Read);
    QObject::connect(&sigNotifier, &QSocketNotifier::activated, &app, [&]() {
        char tmp;
        ::read(s_sigFd[0], &tmp, sizeof(tmp));
        static bool quitting = false;
        if (quitting)
            return;   // a repeat while we wind down
        quitting = true;
        eMule::logInfo(QStringLiteral("Signal received — shutting down gracefully..."));
        quitWithoutPrompt();
    });
    std::signal(SIGTERM, unixSignalHandler);
    std::signal(SIGINT,  unixSignalHandler);
    std::signal(SIGHUP,  unixSignalHandler);
#endif

    // -- Command-line parsing -------------------------------------------------

    eMule::CommandLineExec cli;
    cli.parse(app);

    // Load preferences early so language setting is available for translators
    if (!cli.configOverride().isEmpty()) {
        eMule::AppConfig::setConfigDirOverride(cli.configOverride());
    } else if (const auto core = eMule::AppConfig::isPortableProfile()
                                     ? std::nullopt : eMule::AppConfig::runningUserCore();
               core && !eMule::AppConfig::sameDir(core->configDir,
                                                  eMule::AppConfig::defaultConfigDir())) {
        // The user's core runs from another install (setup vs portable copy): attach
        // to it and its profile instead of starting a second core
        eMule::AppConfig::setAttachedConfigDir(core->configDir);
        s_attachedCoreProgram = core->program;
        eMule::logInfo(QStringLiteral("Core of another install is running (pid %1), using its "
                                      "config at %2")
                           .arg(eMule::argStr(core->pid),
                                eMule::argStr(QDir::toNativeSeparators(core->configDir))));
    }
    const QString configDir = eMule::AppConfig::configDir();
    eMule::CrashHandler::install(configDir + QStringLiteral("/crashes"));

    // --register-file-types / --unregister-file-types: do the one thing and go.
    // Before the splash screen and before any IPC, because a packager's
    // post-install script has no display and no daemon.
    if (cli.handleFileTypeRegistration())
        return 0;

    const QString prefsPath = configDir + QStringLiteral("/preferences.yml");
    // a new config: the core derives the user hash from its ed3k node (§14.2)
    eMule::Preferences::setDeferUserHash(true);
    eMule::thePrefs.load(prefsPath);
    if (eMule::xmasHatOn())
        app.setWindowIcon(eMule::appIcon(/*lowId*/ false, /*xmas*/ true));

    // Opens emuleqt.log / emuleqt_Verbose.log if the GUI switch is on. Re-run
    // once the daemon's GetPreferences answer lands, and after the Options dialog.
    eMule::LogWidget::applyLogFileSettings();

    // A GUI loop that stops (beachball) leaves its stack in crashes/gui-stall-*.stall
    std::optional<eMule::StallWatchdog> stallWatchdog;
    stallWatchdog.emplace(eMule::CrashHandler::crashDir(), eMule::StallWatchdog::kDefaultLimit,
                          std::chrono::seconds(eMule::thePrefs.stallSleepGapSecs()),
                          QStringLiteral("GUI"));
    stallWatchdog->setPhase(QStringLiteral("GUI start"));
    QTimer::singleShot(0, &app, [&stallWatchdog] {
        if (stallWatchdog)
            stallWatchdog->setPhase({});
    });

    // Before the translators: the language lives here, preferences.yml is only
    // the fallback for setups that never picked one in this GUI (#75)
    eMule::theUiState.load(configDir);

    // Determine locale: user-selected language or system default
    QLocale appLocale;
    if (const QString lang = eMule::theUiState.language(eMule::thePrefs.language()); !lang.isEmpty())
        appLocale = QLocale(lang);
    eMule::setDateFormat(eMule::dateFormatModeFromInt(eMule::theUiState.dateFormat()),
                         eMule::theUiState.language(eMule::thePrefs.language()));

    const QStringList translationPaths =
        eMule::AppConfig::langCandidates(QCoreApplication::applicationDirPath());

    // Qt's own translations (edit menus, dialogs, standard buttons): the bundles ship
    // qtbase_*.qm in lang/ (windeployqt --no-translations, report 82: Cut/Copy/Paste in English);
    // a dev build reads Qt's install
    QTranslator qtTranslator;
    bool qtLoaded = false;
    for (const auto& path : translationPaths)
        if ((qtLoaded = qtTranslator.load(appLocale, QStringLiteral("qtbase"), QStringLiteral("_"), path)))
            break;
    if (!qtLoaded)
        qtLoaded = qtTranslator.load(appLocale, QStringLiteral("qt"), QStringLiteral("_"),
                                     QLibraryInfo::path(QLibraryInfo::TranslationsPath));
    if (qtLoaded)
        app.installTranslator(&qtTranslator);

    // Load application translations
    QTranslator appTranslator;
    for (const auto& path : translationPaths) {
        if (appTranslator.load(appLocale, QStringLiteral("emuleqt"), QStringLiteral("_"), path)) {
            app.installTranslator(&appTranslator);
            break;
        }
    }

    // One GUI per user when it starts its own core (issue #29), whatever dir it was
    // installed to, as there is one core per user. Another --config or a portable copy is
    // an instance of its own. With a remote or "local" core a plain start opens another
    // window, but links and files go to the running one: the browser starts us per link.
    std::unique_ptr<eMule::SingleInstance> singleInstance;
    // --core-host (connect script) never owns a core: a window of its own, which gets
    // the links while no normal window is open
    const bool coreOverride = !cli.coreHost().isEmpty();
    // Picked in this GUI (Options, connect dialog); preferences.yml belongs to the local core
    const eMule::RemoteCore savedCore = coreOverride ? eMule::RemoteCore{} : eMule::theUiState.remoteCore();
    const bool savedRemote = !savedCore.host.isEmpty()
                             && eMule::CoreAttachment::isRemoteAddress(savedCore.host);
    if (!cli.screenshotMode() && !cli.newInstance() && eMule::thePrefs.ipcEnabled()) {
        const QString ownedPath = resolveDaemonPath();
        const bool ownsCore = !savedRemote
            && !eMule::CoreAttachment::isRemoteAddress(eMule::thePrefs.ipcListenAddress())
            && !ownedPath.isEmpty() && ownedPath != QStringLiteral("local");
        const bool profile = !cli.configOverride().isEmpty()
                             || eMule::AppConfig::isPortableProfile();
        singleInstance = std::make_unique<eMule::SingleInstance>(
            profile ? QCoreApplication::applicationDirPath() : QString(),
            profile ? configDir : QString());
        if (coreOverride)
            singleInstance->startScriptWindow();
        else switch (singleInstance->start(cli.forwardedArgs(), /*ownWindow*/ !ownsCore)) {
        case eMule::SingleInstance::Start::Run:
            break;
        case eMule::SingleInstance::Start::HandedOver:
            eMule::logInfo(QStringLiteral("Already running for this profile, "
                                          "handed over to it"));
            return 0;
        case eMule::SingleInstance::Start::NoAnswer:
            eMule::logWarning(QStringLiteral("Already running for this profile, "
                                             "but it does not answer"));
            QMessageBox::warning(nullptr, QObject::tr("eMule Qt"),
                QObject::tr("eMule Qt is already running with this configuration "
                            "but does not respond.\n\nStart it with --new-instance "
                            "or --config <dir> to open another window."));
            return 1;
        }
    }

    // Seed bundled config data (webserver assets, template, nodes.dat)
    if (const auto seed = eMule::AppConfig::seedBundledData(configDir);
        seed.seeded || seed.refreshed || seed.conflicts || seed.pruned) {
        eMule::logInfo(QStringLiteral("Bundled data: %1 seeded, %2 refreshed, %3 kept with local "
                               "edits, %4 removed")
                    .arg(seed.seeded).arg(seed.refreshed).arg(seed.conflicts).arg(seed.pruned));
    }
    if (!cli.screenshotMode())
        eMule::theUiState.countStart();
    eMule::CountryFlags::setSettings(eMule::theUiState.showCountryFlags());
    eMule::setSystemFileIcons(eMule::theUiState.systemFileIcons());

    // Start the core now, so it loads while the window is built instead of after.
    // After the seeding above: the daemon seeds the same files. A core that is
    // already there, or cannot be judged, is left to the connect path below.
    auto weOwnDaemon = std::make_shared<bool>(false);
    // The connection to the core dropped and has not come back yet
    auto daemonLost = std::make_shared<bool>(false);
    // Of the core we launched; 0 = none, or not known
    auto daemonPid = std::make_shared<qint64>(0);
    // The last core still holds its profile while saving on the way out
    bool previousCoreStopping = false;
    if (eMule::thePrefs.ipcEnabled() && !coreOverride && !savedRemote
        && !eMule::CoreAttachment::isRemoteAddress(eMule::thePrefs.ipcListenAddress())) {
        const QString earlyPath = resolveDaemonPath();
        const bool ownsCore = !earlyPath.isEmpty() && earlyPath != QStringLiteral("local");
        if (ownsCore)
            claimFreePorts(configDir, !eMule::theUiState.firstStartWizardDone());
        // After an update the updater has just started the core: it may not listen yet
        if (ownsCore && !cli.afterUpdate()
            && ipcPortFree(eMule::thePrefs.ipcListenAddress(), eMule::thePrefs.ipcPort())) {
            // Lock held, port free: the new core waits for it to finish (lockAfterStop)
            previousCoreStopping = eMule::AppConfig::coreRunningFor(configDir);
            if (previousCoreStopping)
                eMule::logInfo(QStringLiteral("The previous core is still shutting down, "
                                              "the new one waits for it"));
            const bool hold = !cli.screenshotMode() && !eMule::theUiState.firstStartWizardDone();
            *weOwnDaemon = launchDaemon(earlyPath, hold, *daemonPid);
            if (*weOwnDaemon)
                eMule::CoreAttachment::instance().noteLaunched();
        }
    }

    // Portable mode gives the file types up on exit (#373). Saved after exec()
    if (!cli.screenshotMode())
        QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [] { eMule::releaseFileTypes(); });

    // Launcher, icons and file types, only once the first start wizard ran: it asks
    // first (#111). Its close does it the first time. Later starts touch the desktop
    // only when the wanted types changed (#121). An old profile's saved defaults are
    // no choice: what is claimed now is adopted, nothing new (#153).
    if (!cli.screenshotMode() && eMule::theUiState.firstStartWizardDone()) {
        eMule::adoptClaimedFileTypes();
        eMule::applyDesktopIntegration();
    }

    // "Tooltip delay" (Options > Display)
    app.setStyle(new eMule::TooltipDelayStyle);

    // "Label:\tvalue" list tooltips in two aligned columns, as MFC draws them
    eMule::ColumnTooltipFilter columnTooltips;
    app.installEventFilter(&columnTooltips);

    // Yes/No order of every message box per platform style guide, native or not
    eMule::MessageBoxButtonOrder messageBoxOrder;
    app.installEventFilter(&messageBoxOrder);

    // The widget with the keyboard focus gets a frame
    new eMule::FocusMarker(&app);

    // Number fields of every dialog wide enough for their text, one width per dialog
    eMule::SpinBoxWidth::DialogFilter spinBoxWidth;
    app.installEventFilter(&spinBoxWidth);

    // Theme and font size (Options > Display), before any widget picks up the defaults
    eMule::applyColorScheme(eMule::theUiState.colorScheme(), true);
    eMule::applyFontScale(eMule::theUiState.fontScalePercent());

    // MFC CemuleDlg::OnInitDialog (srchybrid/EmuleDlg.cpp:395-398): no splash and no
    // window when starting minimized — but never on the very first start, where the
    // wizard has to be seen.
    const bool startMinimized = eMule::thePrefs.startMinimized() && !cli.screenshotMode()
                                && eMule::theUiState.firstStartWizardDone();

    // Splash screen
    StatusSplash* splash = nullptr;
    QElapsedTimer splashShown;
    if (eMule::thePrefs.showSplashScreen() && !startMinimized) {
        splash = new StatusSplash;
        splash->setStatus(QCoreApplication::translate("Splash", "Opening the window..."));
        splash->show();
        splashShown.start();
        QApplication::processEvents();
    }

    // Create and show main window
    eMule::MainWindow mainWindow;
    mainWindow.setFirstStartWizardAllowed(!cli.screenshotMode());
    linkHandler.setMainWindow(&mainWindow);
    if (startMinimized)
        mainWindow.startMinimized(eMule::theUiState.isWindowMaximized());
    else if (eMule::theUiState.isWindowMaximized())
        mainWindow.showMaximized();
    else
        mainWindow.show();

    // Apply custom font on startup
    if (!eMule::thePrefs.logFont().isEmpty()) {
        QFont f;
        f.fromString(eMule::thePrefs.logFont());
        mainWindow.serverPanel()->logWidget()->setCustomFont(f);
        mainWindow.messagesPanel()->setCustomFont(f);
        mainWindow.ircPanel()->setCustomFont(f);
    }

    // Apply --tab and --subtab arguments
    cli.applyTabArgs(mainWindow);

    // IPC client — always used to connect to the daemon
    eMule::IpcClient ipcClient;
    bool isRemote = false;  // true when connected to a non-localhost daemon

    // Releases anything the link handler queued while the daemon was still starting.
    linkHandler.setIpcClient(&ipcClient);

    // Before the connect dialog below: its modal loop closes the splash
    // Shown at least 2 s even with the GUI ready; not in screenshot mode
    holdSplashForFirstConnect(splash, splashShown, cli.screenshotMode() ? 0 : 2'000,
                              eMule::thePrefs.ipcEnabled() && !cli.screenshotMode()
                                  ? &ipcClient : nullptr);
    splash = nullptr;   // owned by its hold now

    if (eMule::thePrefs.ipcEnabled()) {
        ipcClient.setRemotePollingMs(eMule::thePrefs.ipcRemotePollingMs());
        // Determine connection target and whether we should manage a local daemon.
        //
        // Connection modes (isRemote / daemonPath):
        //   isRemote=true,  daemonPath=""       — remote address configured or chosen via dialog
        //   isRemote=false, daemonPath="local"  — daemon already running on localhost (e.g. Docker)
        //   isRemote=false, daemonPath="/path"  — GUI discovers and launches local emulecored
        //   isRemote=false, daemonPath=""        — no binary found → connect dialog (becomes remote)
        //
        // Auth token is sent only when we don't own the daemon (isRemote or "local").
        QString connectHost = eMule::thePrefs.ipcListenAddress();
        uint16_t port = eMule::thePrefs.ipcPort();
        QString daemonPath;
        // Remote core entered in a connect dialog: remembered once it answered
        auto pendingRemote = std::make_shared<eMule::RemoteCore>();

        if (coreOverride) {
            // --core-host from a connect script: this run only, prefs untouched. Treated
            // as remote even on this machine: never launched, never stopped on exit.
            connectHost = cli.coreHost();
            if (cli.corePort() != 0)
                port = cli.corePort();
            isRemote = true;
            eMule::logInfo(QStringLiteral("Core given on the command line: %1:%2")
                               .arg(eMule::argStr(connectHost), eMule::argStr(port)));
        } else if (savedRemote) {
            connectHost = savedCore.host;
            port = savedCore.port;
            isRemote = true;
            eMule::logInfo(QStringLiteral("Saved remote core at %1:%2, skipping local daemon discovery.")
                               .arg(eMule::argStr(connectHost), eMule::argStr(port)));
        } else if (eMule::CoreAttachment::isRemoteAddress(connectHost)) {
            // FAST PATH: remote address configured — skip daemon discovery
            isRemote = true;
            eMule::logInfo(QStringLiteral("Remote core configured at %1:%2 — skipping local daemon discovery.")
                               .arg(eMule::argStr(connectHost), eMule::argStr(port)));
        } else {
            // Local path — try to find the daemon binary
            daemonPath = resolveDaemonPath();
            if (daemonPath.isEmpty()) {
                // No daemon path configured — show connect dialog immediately
                eMule::logWarning(QStringLiteral("No local emulecored binary found."));
                eMule::CoreConnectDialog dlg(&mainWindow);
                if (dlg.exec() == QDialog::Rejected)
                    return 0;  // User chose Exit

                connectHost = dlg.address();
                port = dlg.port();
                ipcClient.setAuthToken(dlg.token());
                isRemote = true;

                // Next launch uses the remote fast path. Not in prefs: every connect
                // reloads those from the file
                if (eMule::CoreAttachment::isRemoteAddress(connectHost)) {
                    *pendingRemote = {connectHost, port, dlg.saveToken() ? dlg.token() : QString()};
                } else {
                    eMule::thePrefs.setIpcListenAddress(connectHost);
                    eMule::thePrefs.setIpcPort(port);
                    if (dlg.saveToken())
                        eMule::thePrefs.setIpcTokens({dlg.token()});
                }
            } else if (daemonPath == QStringLiteral("local")) {
                // "local" mode — assume daemon is already running on localhost
                eMule::logInfo(QStringLiteral("Local mode — connecting to localhost:%1").arg(port));
            }
            if (!isRemote)
                connectHost = eMule::CoreAttachment::dialHost(connectHost);
        }

        // Send auth token only when we don't own the daemon process, or when the
        // core is dialed on one of this machine's own non-loopback addresses: it
        // trusts loopback only.
        const QHostAddress dialAddr(connectHost);
        if (savedRemote) {
            ipcClient.setAuthToken(savedCore.token);
        } else if (!pendingRemote->host.isEmpty()) {
            // token set from the dialog above
        } else if (isRemote || daemonPath == QStringLiteral("local")
            || (!dialAddr.isNull() && !dialAddr.isLoopback())) {
            if (!eMule::thePrefs.ipcTokens().isEmpty())
                ipcClient.setAuthToken(eMule::thePrefs.ipcTokens().first());
        }
        // Connect script's token wins over the saved one
        if (coreOverride) {
            if (const QString envToken = eMule::CommandLineExec::coreTokenFromEnv(); !envToken.isEmpty())
                ipcClient.setAuthToken(envToken);
            qunsetenv("EMULEQT_CORE_TOKEN");   // not handed on to child processes
        }

        eMule::logInfo(QStringLiteral("Connecting to daemon at %1:%2...")
                           .arg(eMule::argStr(connectHost), eMule::argStr(port)));
        eMule::CoreAttachment::instance().setTarget(connectHost, port, isRemote);

        // Wire IPC client to main window and panels
        mainWindow.setIpcClient(&ipcClient);
        mainWindow.kadPanel()->setIpcClient(&ipcClient);
        mainWindow.serverPanel()->setIpcClient(&ipcClient);
        mainWindow.transferPanel()->setIpcClient(&ipcClient);
        mainWindow.searchPanel()->setIpcClient(&ipcClient);
        mainWindow.searchPanel()->setDownloadModel(mainWindow.transferPanel()->downloadModel());
        mainWindow.sharedFilesPanel()->setIpcClient(&ipcClient);
        mainWindow.messagesPanel()->setIpcClient(&ipcClient);
        mainWindow.ircPanel()->setIpcClient(&ipcClient);
        mainWindow.statisticsPanel()->setIpcClient(&ipcClient);
        mainWindow.usenetPanel()->setIpcClient(&ipcClient);
#ifdef EMULE_HAVE_BITTORRENT
        mainWindow.torrentPanel()->setIpcClient(&ipcClient);
#endif
#ifdef EMULE_HAVE_HOSTER_JD
        mainWindow.hosterPanel()->setIpcClient(&ipcClient);
#endif

        // Wire daemon log messages to the LogWidget: the core sends the main log and the
        // tab on screen, for the others only that there is something new
        // PushLogMessage format: [logId(0), category(1), severity(2), message(3), timestamp(4)]
        auto* logWidget = mainWindow.serverPanel()->logWidget();
        QObject::connect(&ipcClient, &eMule::IpcClient::ipcLogMessage,
                         logWidget, &eMule::LogWidget::appendIpcMessage);
        QObject::connect(logWidget, &eMule::LogWidget::channelsWanted,
                         &ipcClient, &eMule::IpcClient::followLogChannels);
        ipcClient.followLogChannels(logWidget->wantedChannels());
        QObject::connect(&ipcClient, &eMule::IpcClient::logActivity,
                         logWidget, &eMule::LogWidget::noteActivity);
        // A remote core shows another TLS certificate than the pinned one: ask.
        // Queued: the signal comes from inside the socket's encrypted() slot.
        QObject::connect(&ipcClient, &eMule::IpcClient::certificateChanged, &mainWindow,
                         [&ipcClient, &mainWindow](const QString& hostPort, const QString& pinned,
                                                   const QString& presented) {
            const auto answer = QMessageBox::warning(&mainWindow, QObject::tr("Core Certificate Changed"),
                QObject::tr("The core at %1 shows a different certificate than the one trusted "
                            "before. This happens when its ipc-cert.pem was regenerated, but can "
                            "also mean someone is intercepting the connection.\n\n"
                            "Trusted: %2\nPresented: %3\n\nTrust the new certificate?")
                    .arg(hostPort, pinned, presented),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (answer == QMessageBox::Yes)
                ipcClient.trustNewCertificate();
        }, Qt::QueuedConnection);
        // Server Info pane. Deliberately NOT the log path: the daemon delivers these
        // over a dedicated push event carrying the reference's LOG_INFO/LOG_SUCCESS
        // distinction, and appendServerInfo takes plain text (it escapes internally).
        QObject::connect(&ipcClient, &eMule::IpcClient::serverMessageReceived,
                         logWidget, [logWidget](const eMule::Ipc::IpcMessage& msg) {
            logWidget->appendServerInfo(
                msg.fieldString(2),
                static_cast<eMule::ServerMsgType>(msg.fieldInt(1)));
        });

        // Every pane that shows text somebody else sent us routes its links in-app
        // rather than handing them to the OS. They arrive as plain text — see
        // TextLinks.h for why they cannot be QUrls — and join the same queue as a link
        // handed to us by the OS or the command line.
        const auto onLink = [&linkHandler](const QString& link) { linkHandler.open(link); };
        QObject::connect(logWidget, &eMule::LogWidget::linkActivated, &mainWindow, onLink);
        QObject::connect(mainWindow.serverPanel(), &eMule::ServerPanel::linkActivated,
                         &mainWindow, onLink);
        QObject::connect(&mainWindow, &eMule::MainWindow::linkActivated, &mainWindow, onLink);
        // dropped on the window: same door
        QObject::connect(&mainWindow, &eMule::MainWindow::linkDropped, &mainWindow, onLink);
        QObject::connect(&mainWindow, &eMule::MainWindow::fileDropped, &mainWindow,
                         [&linkHandler](const QString& path) { linkHandler.openFile(path); });
        QObject::connect(mainWindow.messagesPanel(), &eMule::MessagesPanel::linkActivated,
                         &mainWindow, onLink);
        QObject::connect(mainWindow.ircPanel(), &eMule::IrcPanel::linkActivated,
                         &mainWindow, onLink);
        // A link an IRC peer sent and the options accepted: started without asking,
        // as MFC CIrcMain::ProcessLink
        QObject::connect(mainWindow.ircPanel(), &eMule::IrcPanel::linkReceived, &mainWindow,
                         [&ipcClient, &mainWindow](const QString& link) {
            eMule::Ed2kLinkImporter::importLinks(link, &ipcClient, &mainWindow,
                eMule::Ed2kLinkImporter::Source::Automatic,
                eMule::Ed2kLinkImporter::Prompt::Silent);
        });

        // A burst of log lines arrives as one batch: one repaint for the lot
        QObject::connect(&ipcClient, &eMule::IpcClient::logBatchStarted,
                         logWidget, &eMule::LogWidget::beginBatch);
        QObject::connect(&ipcClient, &eMule::IpcClient::logBatchFinished,
                         logWidget, &eMule::LogWidget::endBatch);
        QObject::connect(&ipcClient, &eMule::IpcClient::logMessageReceived,
                         logWidget, [logWidget](const eMule::Ipc::IpcMessage& msg) {
            const QString cat = msg.fieldString(1);
            const auto severity = static_cast<QtMsgType>(msg.fieldInt(2));
            const QString text = msg.fieldString(3);
            const int64_t ts = msg.fieldInt(4);

            // Use the daemon's original timestamp if available, else current time
            const QString timestamp = ts > 0
                ? QDateTime::fromSecsSinceEpoch(ts).toString(QStringLiteral("HH:mm:ss"))
                : QString{};

            // Color based on severity
            QString colored;
            if (severity == QtWarningMsg)
                colored = QStringLiteral("<font color='%1'>%2</font>")
                              .arg(eMule::roleColorName(eMule::TextRole::Caution), text.toHtmlEscaped());
            else if (severity == QtCriticalMsg || severity == QtFatalMsg)
                colored = QStringLiteral("<font color='%1'><b>%2</b></font>")
                              .arg(eMule::roleColorName(eMule::TextRole::Error), text.toHtmlEscaped());
            else
                colored = QStringLiteral("<font color='%1'>%2</font>")
                              .arg(eMule::roleColorName(eMule::TextRole::Info), text.toHtmlEscaped());

            // Route to the correct tab (pass epoch timestamp as seqId for sorted insertion)
            const qint64 seqId = ts > 0 ? static_cast<qint64>(ts) : 0;
            if (cat == QStringLiteral("emule.kad"))
                logWidget->appendKad(colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.leecher"))
                logWidget->routeLeecher(colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.usenet"))
                logWidget->routeUsenet(severity, colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.torrent"))
                logWidget->routeTorrent(severity, colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.hoster.upload"))
                logWidget->routeHosterUpload(severity, colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.hoster"))
                logWidget->routeHoster(severity, colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.ed3k") || cat == QStringLiteral("emule.ed3k.kad"))
                logWidget->routeEd3k(cat == QStringLiteral("emule.ed3k.kad"), severity, colored, timestamp, seqId);
            else if (cat == QStringLiteral("emule.server"))
                // Raw text, not `colored` — appendServerInfo escapes internally.
                // The pane's real feed is PushServerMessage; this only catches
                // anything the daemon happens to log to emule.server.
                logWidget->appendServerInfo(
                    text, severity == QtCriticalMsg || severity == QtFatalMsg
                              ? eMule::ServerMsgType::Error
                          : severity == QtWarningMsg ? eMule::ServerMsgType::Warning
                                                     : eMule::ServerMsgType::Info);
            else if (cat == QStringLiteral("emule.status")) {
                // MFC LOG_STATUSBAR: main Log tab plus the status bar, warnings included
                logWidget->appendLog(colored, timestamp, seqId);
                eMule::StatusBarNotifier::post(text);
            }
            else if (cat == QStringLiteral("emule.net"))
                logWidget->appendVerbose(colored, timestamp, seqId);
            else if (severity == QtDebugMsg || severity == QtWarningMsg)
                logWidget->appendVerbose(colored, timestamp, seqId);
            else
                logWidget->appendLog(colored, timestamp, seqId);
        });

        QObject::connect(&ipcClient, &eMule::IpcClient::connected,
                         &mainWindow, [&ipcClient, &mainWindow, prefsPath, notices = !cli.screenshotMode()]() {
            eMule::logInfo(QStringLiteral("Connected to daemon via IPC."));

            // Reload preferences from disk so every reconnect starts from a clean
            // YAML baseline — matching the first-connect flow where thePrefs.load()
            // runs before the async GetPreferences/updateFromCbor overlay.
            const bool ipcLog = eMule::thePrefs.enableIpcLog();
            const bool usenetLog = eMule::thePrefs.showUsenetLog();
            eMule::thePrefs.load(prefsPath);
            eMule::thePrefs.setEnableIpcLog(ipcLog);
            eMule::thePrefs.setShowUsenetLog(usenetLog);

            // Request initial eD2K connection state
            eMule::Ipc::IpcMessage reqConn(eMule::Ipc::IpcMsgType::GetConnection);
            ipcClient.sendRequest(std::move(reqConn),
                                  [&mainWindow](const eMule::Ipc::IpcMessage& resp) {
                const QCborMap info = resp.fieldMap(1);
                mainWindow.setNetworkBlocked(info.value(QStringLiteral("netBlocked")).toBool(),
                                             info.value(QStringLiteral("netBlockReason")).toString());
                mainWindow.setConnectionOffline(info.value(QStringLiteral("offline")).toBool(),
                                                 info.value(QStringLiteral("offlineReason")).toString());
                mainWindow.setEd2kServer(info.value(QStringLiteral("serverName")).toString(),
                                         info.value(QStringLiteral("serverUsers")).toInteger());
                mainWindow.setEd2kStatus(
                    info.value(QStringLiteral("connected")).toBool(),
                    info.value(QStringLiteral("connecting")).toBool(),
                    info.value(QStringLiteral("firewalled")).toBool(),
                    info.value(QStringLiteral("lowID")).toBool());
                mainWindow.noteEd2kPorts(info, info.value(QStringLiteral("connected")).toBool()
                                                   && !info.value(QStringLiteral("lowID")).toBool());
                mainWindow.setRelatedSearchSupported(
                    info.value(QStringLiteral("connected")).toBool()
                    && info.value(QStringLiteral("serverRelatedSearch")).toBool());
            });

            // Request initial Kad state
            eMule::Ipc::IpcMessage reqKad(eMule::Ipc::IpcMsgType::GetKadStatus);
            ipcClient.sendRequest(std::move(reqKad),
                                  [&mainWindow](const eMule::Ipc::IpcMessage& resp) {
                const QCborMap info = resp.fieldMap(1);
                mainWindow.setKadStatus(
                    info.value(QStringLiteral("running")).toBool(),
                    info.value(QStringLiteral("connected")).toBool(),
                    info.value(QStringLiteral("firewalled")).toBool(),
                    info.value(QStringLiteral("firewalledVerified")).toBool(),
                    info.value(QStringLiteral("buddyMissing")).toBool());
                mainWindow.setNetworkStats(
                    static_cast<quint32>(info.value(QStringLiteral("ed2kUsers")).toInteger()),
                    static_cast<quint32>(info.value(QStringLiteral("ed2kFiles")).toInteger()),
                    static_cast<quint32>(info.value(QStringLiteral("users")).toInteger()),
                    static_cast<quint32>(info.value(QStringLiteral("files")).toInteger()));
            });

            // Sync GUI thePrefs with daemon's live values so OptionsDialog
            // always has correct data even if opened before the async
            // GetPreferences response inside the dialog arrives.
            eMule::Ipc::IpcMessage reqPrefs(eMule::Ipc::IpcMsgType::GetPreferences);
            ipcClient.sendRequest(std::move(reqPrefs),
                                  [&mainWindow, &ipcClient, notices](const eMule::Ipc::IpcMessage& resp) {
                // A failed reply (the connection dropped first) has no map, and
                // applying one would zero every daemon-owned setting.
                if (!resp.fieldBool(0))
                    return;
                eMule::thePrefs.updateFromCbor(resp.fieldMap(1));
                mainWindow.updateBindScope();
                // Pushes only report changes, so the starting value comes from here.
                const QCborMap prefMap = resp.fieldMap(1);
                ipcClient.setUsenetEnginePaused(
                    prefMap.value(QStringLiteral("usenetEnginePaused")).toBool());
                // logToDiskGui is stored by the daemon (it owns preferences.yml)
                // but acted on here, so the sink follows the value that just landed.
                eMule::LogWidget::applyLogFileSettings();
                // The graph maxima just landed, and the rate scopes are pinned to them.
                if (auto* stats = mainWindow.statisticsPanel())
                    stats->applySettings();
                // The update-URL fields show daemon-owned prefs.
                mainWindow.serverPanel()->refreshUpdateUrl();
                mainWindow.updateSpeedLimitTip();
                mainWindow.kadPanel()->refreshNodesUrl();
                // The folder tree marks what sharedDirs just named.
                mainWindow.sharedFilesPanel()->refreshSharedDirs();
                // ed3k search method follows the daemon's ed3kEnabled
                mainWindow.searchPanel()->setEd3kMethodVisible(eMule::thePrefs.ed3kEnabled());
                mainWindow.searchPanel()->setTorrentSearchVisible(eMule::thePrefs.btEnabled());
                // Torrents / Hoster tabs follow btEnabled / hosterDownloadsOn
                mainWindow.applyFeatureTabs();
                // The lists were built on the local prefs file's showExtControls
                mainWindow.sharedFilesPanel()->applyDisplayOptions();
                mainWindow.transferPanel()->applyExtColumns();
                mainWindow.searchPanel()->applyDisplayOptions();

                // Automatic version check: one now if the interval has elapsed, then
                // hourly. Only once the daemon's prefs are here: versionCheckEnabled off
                // must send nothing. Idempotent, connected() fires on every reconnect.
                QTimer::singleShot(2000, &mainWindow, [&mainWindow, notices]() {
                    if (notices)
                        mainWindow.checkCoreVersion();
                    mainWindow.startVersionChecks();
                });
            });
        });

        // On first connection failure, try launching the daemon binary (local path only).
        // IpcClient auto-reconnects with exponential backoff regardless.
        if (*weOwnDaemon) {
            // Past the core's own wait for its predecessor (100 s)
            if (previousCoreStopping)
                ipcClient.setStartGraceMs(120'000);
            ipcClient.expectDaemonStart();
        } else if (cli.afterUpdate()) {
            // The updated core loads (or rolls back) meanwhile; only then is one launched
            constexpr int kAfterUpdateGraceMs = 120'000;
            ipcClient.setStartGraceMs(kAfterUpdateGraceMs);
            ipcClient.expectDaemonStart();
        }
        // Connect dialog (address, port, token): local mode on a failed dial, and in
        // every mode from the status bar's reconnect icon
        struct LastCore {
            QString host;
            uint16_t port = 0;
            QString token;
        };
        auto lastCore = std::make_shared<LastCore>();
        auto connectDlg = std::make_shared<QPointer<eMule::CoreConnectDialog>>();
        // Local core gone (nothing on its port): dialing alone can never succeed,
        // so the dialog's buttons start one: the configured binary, else the bundled one
        const auto startLocalCoreIfDown = [&ipcClient, weOwnDaemon, daemonLost, daemonPid, daemonPath] {
            if (ipcClient.daemonStarting()
                || !ipcPortFree(eMule::thePrefs.ipcListenAddress(), eMule::thePrefs.ipcPort()))
                return;
            const bool ownBinary = !daemonPath.isEmpty() && daemonPath != QStringLiteral("local");
            const QString path = ownBinary ? daemonPath : bundledDaemonPath();
            if (path.isEmpty()) {
                eMule::logWarning(QStringLiteral("No local emulecored binary found to start."));
                return;
            }
            if (launchDaemon(path, false, *daemonPid)) {
                *weOwnDaemon = true;
                *daemonLost = false;
                eMule::CoreAttachment::instance().noteLaunched();
                ipcClient.expectDaemonStart();
            }
        };
        // quitOnCancel: the automatic one (local mode, nothing else to fall back on);
        // opened from the status bar, Cancel only closes it
        const auto openConnectDialog = [&mainWindow, &ipcClient, lastCore, connectDlg, prefsPath,
                                        pendingRemote, startLocalCoreIfDown](bool quitOnCancel) {
            if (auto open = *connectDlg) {
                open->show();
                open->raise();
                open->activateWindow();
                return;
            }
            // open(), not exec(): this runs inside the socket's error signal, and
            // a nested event loop there keeps the retry timer waiting on the dialog
            auto* dlg = new eMule::CoreConnectDialog(&mainWindow);
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->setExitQuits(quitOnCancel);
            *connectDlg = dlg;
            const bool haveLast = lastCore->port != 0;
            if (haveLast)
                dlg->setTarget(lastCore->host, lastCore->port, lastCore->token);
            else
                dlg->setTarget(ipcClient.daemonHost(), ipcClient.daemonPort(),
                               ipcClient.authToken());
            dlg->setLastCoreAvailable(haveLast);
            // Repeatable; auto-reconnect keeps trying meanwhile, connected() closes it
            QObject::connect(dlg, &eMule::CoreConnectDialog::retryLastCoreRequested,
                             &mainWindow, [&ipcClient, lastCore, pendingRemote, startLocalCoreIfDown] {
                *pendingRemote = {};
                eMule::logInfo(QStringLiteral("Retrying last core at %1:%2...")
                                   .arg(eMule::argStr(lastCore->host), eMule::argStr(lastCore->port)));
                const bool remote = eMule::CoreAttachment::isRemoteAddress(lastCore->host);
                eMule::CoreAttachment::instance().setTarget(lastCore->host, lastCore->port, remote);
                ipcClient.setAuthToken(lastCore->token);
                if (!remote)
                    startLocalCoreIfDown();
                ipcClient.connectToDaemon(lastCore->host, lastCore->port);
            });
            QObject::connect(dlg, &QDialog::accepted, &mainWindow, [dlg, &ipcClient, prefsPath, pendingRemote, startLocalCoreIfDown] {
                const bool remote = eMule::CoreAttachment::isRemoteAddress(dlg->address());
                *pendingRemote = {};
                if (remote) {
                    *pendingRemote = {dlg->address(), dlg->port(),
                                      dlg->saveToken() ? dlg->token() : QString()};
                } else {
                    eMule::theUiState.setRemoteCore({});
                    eMule::CoreAttachment::forgetRemoteInPrefs(prefsPath, dlg->address(), dlg->port());
                    eMule::thePrefs.setIpcListenAddress(dlg->address());
                    eMule::thePrefs.setIpcPort(dlg->port());
                }
                eMule::CoreAttachment::instance().setTarget(dlg->address(), dlg->port(), remote);
                ipcClient.setAuthToken(dlg->token());
                if (!remote && dlg->saveToken() && !dlg->token().isEmpty())
                    eMule::thePrefs.setIpcTokens({dlg->token()});
                if (!remote)
                    startLocalCoreIfDown();
                // QString overload: a remote hostname is no QHostAddress
                ipcClient.connectToDaemon(eMule::CoreAttachment::dialHost(dlg->address()), dlg->port());
            });
            if (quitOnCancel)
                QObject::connect(dlg, &QDialog::rejected, &mainWindow, &eMule::MainWindow::forceQuit);
            eMule::ModalHost::open(dlg);   // usable over Options too
        };
        QObject::connect(&ipcClient, &eMule::IpcClient::connected,
                         &mainWindow, [&ipcClient, lastCore, connectDlg, pendingRemote]() {
            if (!pendingRemote->host.isEmpty()) {
                eMule::theUiState.setRemoteCore(*pendingRemote);
                *pendingRemote = {};
            }
            *lastCore = {ipcClient.daemonHost(), ipcClient.daemonPort(), ipcClient.authToken()};
            // Back by auto-reconnect or retry: the dialog has nothing left to ask
            if (auto dlg = *connectDlg) {
                QObject::disconnect(dlg, &QDialog::rejected, nullptr, nullptr);
                dlg->close();
                eMule::logInfo(QStringLiteral("Core reachable again — connect dialog closed."));
            }
            *connectDlg = nullptr;
        });
        QObject::connect(&mainWindow, &eMule::MainWindow::coreConnectRequested, &mainWindow,
                         [openConnectDialog] {
            eMule::logInfo(QStringLiteral("Connect dialog opened from the status bar."));
            openConnectDialog(false);
        });

        if (!isRemote && daemonPath == QStringLiteral("local")) {
            // "local" mode: daemon should already be running; show dialog on failure
            QObject::connect(&ipcClient, &eMule::IpcClient::connectionFailed,
                             &mainWindow, [&ipcClient, connectDlg, openConnectDialog](const QString& error) {
                if (ipcClient.daemonStarting())
                    return;   // launched, still loading
                eMule::logWarning(QStringLiteral("Daemon not reachable (%1)").arg(error));
                // A requested restart comes back by itself; auto-reconnect picks it up
                if (ipcClient.daemonRestarting() || *connectDlg)
                    return;
                eMule::logInfo(QStringLiteral("Core not reachable — showing connect dialog."));
                openConnectDialog(true);
            });
        } else if (!isRemote && !daemonPath.isEmpty()) {
            QObject::connect(&ipcClient, &eMule::IpcClient::connectionFailed,
                             &app, [&ipcClient, daemonPath, weOwnDaemon, daemonLost, daemonPid, wizardAllowed = !cli.screenshotMode()](const QString& error) {
                if (ipcClient.daemonStarting())
                    return;   // launched, still loading
                eMule::logWarning(QStringLiteral("Daemon not reachable (%1)").arg(error));
                if (ipcClient.daemonRestarting())
                    return;   // it starts itself again
                if (eMule::CoreAttachment::instance().isRemote())
                    return;   // switched to a remote core meanwhile: nothing to launch here
                // Ours and never lost: it was launched and has not come up. Not twice.
                if (*weOwnDaemon && !*daemonLost)
                    return;
                // Something still holds the port: the core is alive, only too busy
                // to answer. A second one could not bind anyway.
                if (!ipcPortFree(eMule::thePrefs.ipcListenAddress(), eMule::thePrefs.ipcPort()))
                    return;
                // Read at launch time: a relaunch after the wizard must connect
                const bool hold = wizardAllowed && !eMule::theUiState.firstStartWizardDone();
                if (launchDaemon(daemonPath, hold, *daemonPid)) {
                    *weOwnDaemon = true;
                    *daemonLost = false;
                    eMule::CoreAttachment::instance().noteLaunched();
                    ipcClient.expectDaemonStart();
                }
            });
            // A lost connection only allows the relaunch above; it is not the end of
            // the daemon. Giving up ownership here left a core that was merely slow
            // to answer a keepalive running after quit, for every later session too.
            QObject::connect(&ipcClient, &eMule::IpcClient::disconnected,
                             &app, [&ipcClient, daemonLost]() {
                // A requested restart brings back the daemon by itself
                if (!ipcClient.daemonRestarting())
                    *daemonLost = true;
            });
            QObject::connect(&ipcClient, &eMule::IpcClient::connected,
                             &app, [&ipcClient, weOwnDaemon, daemonLost, daemonPid]() {
                *daemonLost = false;
                // The pid we launched goes stale on a Windows restart (a new
                // process), and is unknown from a console start: take the core's own
                // Also for an attached core, so exit can stop it when unreachable
                if ((*weOwnDaemon || eMule::CoreAttachment::instance().stopsOnExit())
                    && ipcClient.corePid() > 0)
                    *daemonPid = ipcClient.corePid();
            });
        } else {
            QObject::connect(&ipcClient, &eMule::IpcClient::connectionFailed,
                             &app, [](const QString& error) {
                eMule::logWarning(QStringLiteral("Daemon not reachable (%1)").arg(error));
            });
        }

        // Wire eD2K push events to the status bar
        QObject::connect(&ipcClient, &eMule::IpcClient::serverStateChanged,
                         &mainWindow, [&mainWindow](const eMule::Ipc::IpcMessage& msg) {
            const QCborMap info = msg.fieldMap(0);
            mainWindow.setNetworkBlocked(info.value(QStringLiteral("netBlocked")).toBool(),
                                         info.value(QStringLiteral("netBlockReason")).toString());
            mainWindow.setConnectionOffline(info.value(QStringLiteral("offline")).toBool(),
                                             info.value(QStringLiteral("offlineReason")).toString());
            mainWindow.setEd2kServer(info.value(QStringLiteral("serverName")).toString(),
                                     info.value(QStringLiteral("serverUsers")).toInteger());
            mainWindow.setEd2kStatus(
                info.value(QStringLiteral("connected")).toBool(),
                info.value(QStringLiteral("connecting")).toBool(),
                info.value(QStringLiteral("firewalled")).toBool(),
                info.value(QStringLiteral("lowID")).toBool());
            mainWindow.noteEd2kPorts(info, info.value(QStringLiteral("connected")).toBool()
                                               && !info.value(QStringLiteral("lowID")).toBool());
            mainWindow.setRelatedSearchSupported(
                info.value(QStringLiteral("connected")).toBool()
                && info.value(QStringLiteral("serverRelatedSearch")).toBool());
        });

        // Wire Kad push events to the status bar
        QObject::connect(&ipcClient, &eMule::IpcClient::kadUpdated,
                         &mainWindow, [&mainWindow](const eMule::Ipc::IpcMessage& msg) {
            const QCborMap info = msg.fieldMap(0);
            mainWindow.setKadStatus(
                info.value(QStringLiteral("running")).toBool(),
                info.value(QStringLiteral("connected")).toBool(),
                info.value(QStringLiteral("firewalled")).toBool(),
                info.value(QStringLiteral("firewalledVerified")).toBool(),
                info.value(QStringLiteral("buddyMissing")).toBool());
            mainWindow.noteEd2kPorts(info, info.value(QStringLiteral("connected")).toBool()
                                               && !info.value(QStringLiteral("firewalled")).toBool());
            mainWindow.setNetworkStats(
                static_cast<quint32>(info.value(QStringLiteral("ed2kUsers")).toInteger()),
                static_cast<quint32>(info.value(QStringLiteral("ed2kFiles")).toInteger()),
                static_cast<quint32>(info.value(QStringLiteral("users")).toInteger()),
                static_cast<quint32>(info.value(QStringLiteral("files")).toInteger()));
        });

        // Wire notification push events to system tray popups. "Download added" comes
        // as a PushNotifierEvent with the names (below), not with PushDownloadAdded.
        // The chat panel knows whether the message opened a session and whether it is
        // being read; a session that is closed counts as new again (MFC
        // ChatSelector.cpp:227-248).
        QObject::connect(mainWindow.messagesPanel(), &eMule::MessagesPanel::unseenChatMessage,
                         &mainWindow, [&mainWindow](const QString& user, const QString& text, bool newChat) {
            if (!eMule::thePrefs.notifyOnChat())
                return;
            if (!newChat && !eMule::thePrefs.notifyOnChatMsg())
                return;
            mainWindow.showNotification(QObject::tr("Message from %1").arg(user),
                                        QStringLiteral("'%1'").arg(text));
        });
        QObject::connect(&ipcClient, &eMule::IpcClient::notifierEvent,
                         &mainWindow, [&mainWindow, &ipcClient](const eMule::Ipc::IpcMessage& msg) {
            using eMule::Ipc::NotifierEvent;
            const auto kind = static_cast<NotifierEvent>(msg.fieldInt(0));
            const bool added = kind == NotifierEvent::DownloadAdded;
            const QCborArray exposed = kind == NotifierEvent::Ed3kAnonExposed ? msg.fieldArray(2) : QCborArray();
            qint64 total = added ? msg.fieldInt(2) : exposed.at(1).toInteger();
            QString more = exposed.at(0).toString();
            if (kind == NotifierEvent::DriveLost) {
                constexpr qsizetype kFoldersMax = 3;
                QStringList folders;
                for (const QCborValue& v : msg.fieldArray(2))
                    folders << QDir::toNativeSeparators(v.toString());
                total = folders.size();
                more = folders.mid(0, kFoldersMax).join(u'\n');
            }
            const eMule::NotifierText note = eMule::notifierEventText(kind, msg.fieldString(1), total, more);
            const bool wanted = added ? eMule::thePrefs.notifyOnDownloadAdded()
                              : note.urgent ? eMule::thePrefs.notifyOnUrgent()
                                            : eMule::thePrefs.notifyOnDownloadFinished();
            if (!wanted)
                return;

            // Click: open the finished file when asked to and the core shares our
            // disk (MFC shell-opens it); downloads otherwise show the Transfers window.
            std::function<void()> onClick;
            if (added || kind == NotifierEvent::DownloadFinished) {
                QString path;
                if (kind == NotifierEvent::DownloadFinished
                    && eMule::thePrefs.notifyOpenFinishedOnClick()
                    && ipcClient.isLocalConnection())
                    path = msg.fieldString(2);
                onClick = [&mainWindow, path]() {
                    // Logged: a click that silently falls back is hard to tell apart (#160)
                    const auto showTransfers = [&mainWindow] {
                        mainWindow.restoreWindow();
                        mainWindow.switchToTab(eMule::MainWindow::TabTransfers);
                    };
                    if (path.isEmpty())
                        return showTransfers();
                    eMule::findLocalFile(&mainWindow, {path}, [path, showTransfers](const QString& found) {
                        if (found.isEmpty()) {
                            eMule::logDebug(QStringLiteral("Pop-up click: '%1' not found").arg(path));
                            return showTransfers();
                        }
                        eMule::openLocalPath(path, qApp, [path, showTransfers](bool opened) {
                            if (opened)
                                return eMule::logDebug(QStringLiteral("Pop-up click: opened '%1'").arg(path));
                            showTransfers();   // openLocalPath() logged why
                        });
                    });
                };
            }
            mainWindow.showNotification(note.title, note.text, std::move(onClick));
        });
        QObject::connect(&ipcClient, &eMule::IpcClient::logMessageReceived,
                         &mainWindow, [&mainWindow](const eMule::Ipc::IpcMessage& msg) {
            if (eMule::thePrefs.notifyOnLog()) {
                const auto severity = static_cast<QtMsgType>(msg.fieldInt(2));
                // Only notify on warnings and above to avoid spamming
                if (severity >= QtWarningMsg) {
                    mainWindow.notifyLogEntry(msg.fieldString(3));
                }
            }
        });

        // Reset status when IPC connection to daemon is lost
        QObject::connect(&ipcClient, &eMule::IpcClient::disconnected,
                         &mainWindow, [&mainWindow]() {
            mainWindow.setEd2kStatus(false, false, false, false);
            mainWindow.setRelatedSearchSupported(false);
            mainWindow.setKadStatus(false, false, false);
            mainWindow.setNetworkStats(0, 0, 0, 0);
            mainWindow.updateTransferRates(0.0, 0.0, 0.0, 0.0);
            mainWindow.clearTaskbarProgress();
            mainWindow.setSaveFolderSpace({});
        });

        // Poll transfer rates for the status bar (1 second interval)
        auto* rateTimer = new QTimer(&app);
        rateTimer->setInterval(1000);
        QObject::connect(rateTimer, &QTimer::timeout, &app,
                         [&ipcClient, &mainWindow, &configDir]() {
            if (!ipcClient.isConnected())
                return;
            eMule::Ipc::IpcMessage req(eMule::Ipc::IpcMsgType::GetStats);
            ipcClient.sendPoll(&mainWindow, std::move(req),
                                  [&mainWindow, &configDir](const eMule::Ipc::IpcMessage& resp) {
                if (resp.type() != eMule::Ipc::IpcMsgType::Result || !resp.fieldBool(0))
                    return;
                const QCborMap stats = resp.fieldMap(1);
                auto val = [&](QLatin1StringView k) {
                    return stats.value(QString(k)).toDouble();
                };
                // Totals of every network: status bar, title, tray and MiniMule
                const double upRate = val(QLatin1StringView("rateUp"))
                                    + val(QLatin1StringView("rateUpBt"))
                                    + val(QLatin1StringView("rateUpHoster"));
                const double downRate = val(QLatin1StringView("rateDown"))
                                      + val(QLatin1StringView("rateDownUsenet"))
                                      + val(QLatin1StringView("rateDownBt"))
                                      + val(QLatin1StringView("rateDownEd3k"))
                                      + val(QLatin1StringView("rateDownHoster"));
                mainWindow.updateTransferRates(
                    upRate, downRate,
                    val(QLatin1StringView("upOverheadRate")),
                    val(QLatin1StringView("downOverheadRate"))
                        + val(QLatin1StringView("rateDownEd3kOverhead")));
                mainWindow.setSessionTotals(stats.value(QStringLiteral("sessionTotals")).toMap());

                // Upload SpeedSense pane; absent while the option is off
                const QCborValue uss = stats.value(QStringLiteral("uss"));
                if (uss.isMap()) {
                    const QCborMap u = uss.toMap();
                    mainWindow.setUssStatus(true, static_cast<int>(u.value(QStringLiteral("state")).toInteger()),
                        u.value(QStringLiteral("limit")).toInteger(),
                        u.value(QStringLiteral("latency")).toInteger(),
                        u.value(QStringLiteral("lowest")).toInteger(),
                        u.value(QStringLiteral("msTolerance")).toBool());
                } else {
                    mainWindow.setUssStatus(false, 0, 0, 0, 0, false);
                }

                // Update stream token for preview streaming
                if (auto st = stats.value(QStringLiteral("streamToken")); st.isString())
                    mainWindow.setStreamToken(st.toString());
                if (const QCborValue https = stats.value(QStringLiteral("streamHttps")); https.isBool())
                    eMule::setDaemonWebEndpoint(true, https.toBool(),
                        stats.value(QStringLiteral("streamLocalHost")).toString(),
                        static_cast<uint16_t>(stats.value(QStringLiteral("streamPort")).toInteger()));
                else
                    eMule::setDaemonWebEndpoint(false);

                // Update MiniMule popup stats
                const int completedDl = static_cast<int>(
                    stats.value(QStringLiteral("completedDownloads")).toInteger());
                const qint64 freeSpace =
                    stats.value(QStringLiteral("freeTempSpace")).toInteger();
                mainWindow.updateMiniMule(completedDl, freeSpace);
                mainWindow.setSaveFolderSpace(stats.value(QStringLiteral("saveFolderSpace")).toMap());

                // Taskbar / Dock progress over every network's unpaused downloads
                auto num = [&](QLatin1StringView k) {
                    return stats.value(QString(k)).toInteger();
                };
                mainWindow.updateTaskbarProgress(num(QLatin1StringView("progressDownSize")),
                                                 num(QLatin1StringView("progressDownDone")),
                                                 num(QLatin1StringView("progressTransferring")),
                                                 num(QLatin1StringView("progressErrors")));

                // Write online signature file if enabled
                if (eMule::thePrefs.enableOnlineSignature()) {
                    int connStatus = 0;
                    if (mainWindow.isEd2kConnected()) connStatus |= 1;
                    if (mainWindow.isKadConnected()) connStatus |= 2;
                    const QByteArray sig = QByteArray::number(connStatus) + '\n'
                        + QByteArray::number(upRate, 'f', 1) + '\n'
                        + QByteArray::number(downRate, 'f', 1) + '\n' + "0\n";
                    // every second: off the GUI thread, without a commit
                    eMule::BackgroundFileWriter::instance().write(
                        configDir + QStringLiteral("/onlinesig.dat"), sig,
                        [](const QString& path, const QByteArray& data) {
                            QFile sigFile(path);
                            return sigFile.open(QIODevice::WriteOnly | QIODevice::Text)
                                && sigFile.write(data) == data.size();
                        });
                }
            });
        });
        QObject::connect(&ipcClient, &eMule::IpcClient::connected,
                         rateTimer, [rateTimer]() { rateTimer->start(); });
        QObject::connect(&ipcClient, &eMule::IpcClient::disconnected,
                         rateTimer, [rateTimer]() { rateTimer->stop(); });

        // When the GUI closes, shut down the daemon only if we launched it.
        // If the daemon was already running independently, leave it alone.
        // The core installs an update: quit, leave it running; the updater
        // starts it again and reopens us
        auto coreUpdating = std::make_shared<bool>(false);
        QObject::connect(&ipcClient, &eMule::IpcClient::coreUpdating,
                         &app, [coreUpdating](const QString& version, bool reopened) {
            if (!reopened) {
                // Remote, or the updater could not start us again: stay and reconnect
                eMule::logInfo(QStringLiteral("Core is updating to v%1, waiting for it").arg(version));
                return;
            }
            if (*coreUpdating)
                return;
            *coreUpdating = true;
            eMule::logInfo(QStringLiteral("Core is updating to v%1 — closing, it reopens afterwards").arg(version));
            quitWithoutPrompt();
            // The updater waits for this process: never let a box or a modal loop
            // that ignored the close keep it up. Ask again, then end it hard.
            auto* watchdog = new QTimer(qApp);
            auto tries = std::make_shared<int>(0);
            QObject::connect(watchdog, &QTimer::timeout, qApp, [tries] {
                constexpr int kMaxTries = 10;   // 2 s each
                if (++*tries < kMaxTries) {
                    if (QWidget* popup = QApplication::activePopupWidget())
                        popup->close();
                    quitWithoutPrompt();
                    return;
                }
                eMule::logWarning(QStringLiteral("GUI did not close for the core update, exiting now"));
                eMule::releaseFileTypes();   // no aboutToQuit on this way out
                eMule::theUiState.save();
                // queued on the writer: _Exit() would lose it. A dead disk does not hold us
                std::promise<void> written;
                auto landed = written.get_future();
                std::thread([&written] {
                    eMule::BackgroundFileWriter::instance().flush();
                    written.set_value();
                }).detach();
                landed.wait_for(std::chrono::seconds(5));
                std::fflush(nullptr);
                std::_Exit(0);
            });
            watchdog->start(2000);
        });

        // Attached (launched by us, or by the user's choice) stops the core.
        // A screenshot run leaves a core it found running alone: another GUI may use it.
        const auto stopsCore = [weOwnDaemon, screenshot = cli.screenshotMode()] {
            return eMule::CoreAttachment::instance().stopsOnExit() && (!screenshot || *weOwnDaemon);
        };
        // The connected core's process when it is this profile's local one. Only when the
        // profile's lock names it: a containerised core's pid means nothing here
        const auto localCorePid = [&ipcClient]() -> qint64 {
            const qint64 pid = ipcClient.corePid();
            return pid > 0 && eMule::AppConfig::corePidFor(eMule::AppConfig::configDir()) == pid
                           && processAlive(pid) ? pid : 0;
        };
        // SIGTERM too: a core whose event loop is stuck never reads the request,
        // the signal still starts its exit deadline (#129)
        const auto signalLocalCore = [](qint64 pid) {
#ifndef Q_OS_WIN
            if (pid > 0)
                stopCoreProcess(pid);
#else
            Q_UNUSED(pid);
#endif
        };
        const auto stopConnectedCore = [&ipcClient, localCorePid, signalLocalCore] {
            eMule::logInfo(QStringLiteral("Shutting down daemon (attached)..."));
            const qint64 pid = localCorePid();
            ipcClient.sendShutdown();
            signalLocalCore(pid);
        };
        // Waited for under the splash, local or remote; the GUI goes once it is down
        auto* shutdownGate = new CoreShutdownGate(&mainWindow, &ipcClient, {
            .coreToStop = [&ipcClient, coreUpdating, stopsCore] {
                return !*coreUpdating && ipcClient.isConnected() && stopsCore();
            },
            .localPid = localCorePid,
            .stopCore = [&ipcClient, localCorePid, signalLocalCore] {
                eMule::logInfo(QStringLiteral("Shutting down daemon (attached)..."));
                const qint64 pid = localCorePid();
                ipcClient.requestStop();
                signalLocalCore(pid);
            },
        });

        QObject::connect(&app, &QCoreApplication::aboutToQuit,
                         &ipcClient, [&ipcClient, weOwnDaemon, daemonPid, coreUpdating, stopsCore,
                                      stopConnectedCore, shutdownGate]() {
            if (*coreUpdating || shutdownGate->handled()) {
                ipcClient.disconnectFromDaemon();
                return;
            }
            const bool stopCore = stopsCore();
            if (stopCore && ipcClient.isConnected()) {
                stopConnectedCore();
            } else {
                ipcClient.disconnectFromDaemon();
                // Attached, but the connection is down: there is nobody to ask
                if (stopCore)
                    terminateUnreachableDaemon(*daemonPid, *weOwnDaemon,
                                               eMule::AppConfig::configDir());
                else if (*weOwnDaemon)
                    eMule::logInfo(QStringLiteral("Core detached, left running"));
            }
        });

        // Connect using hostname overload (handles both IPs and hostnames)
        // Says so when the core does not come up, instead of retrying in silence.
        // Not for a screenshot run: a box would end up in the picture.
        if (!cli.screenshotMode()) {
            auto* startWatch = new eMule::CoreStartWatch(&ipcClient, &app);
            const bool launchesCore = !isRemote && !daemonPath.isEmpty()
                                   && daemonPath != QStringLiteral("local");
            eMule::CoreStartWatch::Probes probes;
            if (launchesCore) {
                probes.coreAlive = [&ipcClient, weOwnDaemon, daemonPid] {
                    // Unknown pid (console start), not ours, or restarting itself
                    if (!*weOwnDaemon || *daemonPid <= 0 || ipcClient.daemonRestarting()
                        || eMule::CoreAttachment::instance().isRemote())
                        return true;
                    return processAlive(*daemonPid);
                };
            }
            if (!isRemote) {
                probes.portFree = [] {
                    return !eMule::CoreAttachment::instance().isRemote()
                        && ipcPortFree(eMule::thePrefs.ipcListenAddress(), eMule::thePrefs.ipcPort());
                };
            }
            startWatch->setProbes(std::move(probes));

            // Start the core again if it is gone and nothing else took the port,
            // then wait for it afresh. Shared by Retry and the one automatic relaunch.
            const auto relaunchCore = [&ipcClient, startWatch, launchesCore, daemonPath,
                                       weOwnDaemon, daemonLost, daemonPid] {
                if (launchesCore && !eMule::CoreAttachment::instance().isRemote()
                    && ipcPortFree(eMule::thePrefs.ipcListenAddress(), eMule::thePrefs.ipcPort())
                    && launchDaemon(daemonPath, false, *daemonPid)) {
                    *weOwnDaemon = true;
                    *daemonLost = false;
                    eMule::CoreAttachment::instance().noteLaunched();
                    ipcClient.expectDaemonStart();
                }
                ipcClient.connectToDaemon(ipcClient.daemonHost(), ipcClient.daemonPort());
                startWatch->restart();
            };

            const bool localMode = daemonPath == QStringLiteral("local");
            // A core that dies on start is started again once, silently. Only once:
            // one that dies every time would loop; the box and its Retry take over.
            auto autoRelaunched = std::make_shared<bool>(false);
            QObject::connect(startWatch, &eMule::CoreStartWatch::problemChanged, &mainWindow,
                             [&mainWindow, localMode, launchesCore, autoRelaunched,
                              relaunchCore](eMule::CoreStartWatch::Problem problem) {
                // "local" mode already asks for another address when nothing listens
                if (localMode && problem == eMule::CoreStartWatch::Problem::Unreachable)
                    return;
                if (problem == eMule::CoreStartWatch::Problem::CoreExited && launchesCore
                    && !*autoRelaunched) {
                    *autoRelaunched = true;
                    eMule::logWarning(QStringLiteral("The core stopped right after start, starting it again"));
                    // Queued: restarting the watch from inside its own signal re-enters it
                    QTimer::singleShot(0, &mainWindow, relaunchCore);
                    return;
                }
                mainWindow.showCoreStartProblem(problem);
            });
            QObject::connect(&mainWindow, &eMule::MainWindow::coreRetryRequested, &app,
                             [relaunchCore] {
                eMule::logInfo(QStringLiteral("Retrying the core connection"));
                relaunchCore();
            });
            startWatch->restart();
        }

        ipcClient.connectToDaemon(connectHost, port);
    } else {
        eMule::logInfo(QStringLiteral("IPC disabled in settings."));
    }

    // A later start of this profile: come to the front and take over its links.
    // Queued: an import asks in a dialog, and this runs inside a socket signal.
    if (singleInstance) {
        QObject::connect(singleInstance.get(), &eMule::SingleInstance::activationRequested,
                         &mainWindow, [&mainWindow, &linkHandler](const QStringList& args,
                                                                  const QString& token) {
            QTimer::singleShot(0, &mainWindow, [&mainWindow, &linkHandler, args, token] {
                // #119: a download link added without asking stays in the background; with
                // the confirmation on, the link handler raises before its box. Other ed3k
                // links (room, friend, node, ...) always ask, so they still raise here
                const bool silentAdd = eMule::theUiState.addLinksWithoutConfirm()
                    && std::ranges::any_of(args, [](const QString& a) {
                           return a.startsWith(QStringLiteral("ed2k:"), Qt::CaseInsensitive)
                               || a.startsWith(QStringLiteral("ed3k:file?"), Qt::CaseInsensitive)
                               || a.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive);
                       });
                if (!silentAdd)
                    mainWindow.restoreWindow(token);
                eMule::CommandLineExec::openArguments(args, linkHandler);
            });
        });
    }

    // Handle ed2k:// positional args and --screenshot/--options. The macOS Apple Event
    // route is already live — linkHandler went up before the splash screen.
    cli.handleOpenArguments(linkHandler);
    cli.setupScreenshotTimer(app, mainWindow);

    const int result = QApplication::exec();
    stallWatchdog.reset();   // the teardown runs outside the loop

    // Write disconnected online signature on exit
    if (eMule::thePrefs.enableOnlineSignature()) {
        QFile sigFile(configDir + QStringLiteral("/onlinesig.dat"));
        if (sigFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
            QTextStream ts(&sigFile);
            ts << "0\n0.0\n0.0\n0\n";
        }
    }

    // Save UI state to its own file (not preferences.yml)
    eMule::theUiState.save(configDir);

    // Only save preferences when connected to a remote daemon — the GUI owns
    // its local copy in that scenario.  When connected to a local daemon we
    // launched, the daemon is the sole writer of preferences.yml.
    // A core picked in this GUI leaves the file alone: it is the local core's profile.
    if (isRemote && !savedRemote && eMule::CoreAttachment::instance().isRemote()) {
        eMule::thePrefs.save();
    } else if (savedRemote && !eMule::AppConfig::coreRunningFor(configDir)) {
        // Only what the next GUI start reads before it connects
        eMule::Preferences own;
        if (own.load(prefsPath)) {
            own.setStartMinimized(eMule::thePrefs.startMinimized());
            own.setShowSplashScreen(eMule::thePrefs.showSplashScreen());
            own.setLogFont(eMule::thePrefs.logFont());
            own.save();
        }
    }

    // uistate.yml, StoredSearches.json: queued, on disk before the process goes
    eMule::BackgroundFileWriter::instance().flush();
    return result;
}
