#include "pch.h"
/// @file CompletionCommand.cpp
/// @brief "Run a program when a download completes" — implementation.

#include "utils/CompletionCommand.h"

#include "utils/Log.h"

#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>

#include <algorithm>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace eMule {

namespace {

/// A value as one argument: no control characters (a torrent's name may hold any).
QString cleaned(QString value, CompletionCommand::Target target)
{
    for (QChar& c : value) {
        if (c.category() == QChar::Other_Control)
            c = u' ';
        else if (target == CompletionCommand::Target::CmdExe) {
            // cmd.exe: a quote ends the argument, %VAR% expands also inside quotes
            if (c == u'"')
                c = u'\'';
            else if (c == u'%')
                c = u'_';
        }
    }
    return value;
}

} // namespace

void CompletedDownload::setPaths(const QStringList& paths)
{
    files = int(paths.size());
    contentPath.clear();
    rootPath.clear();
    savePath.clear();
    if (paths.isEmpty())
        return;
    if (paths.size() == 1) {
        contentPath = QDir::toNativeSeparators(paths.first());
        savePath = QDir::toNativeSeparators(QFileInfo(paths.first()).absolutePath());
        return;
    }
    // the folder all of them are in
    QString common = QFileInfo(paths.first()).absolutePath();
    for (const QString& p : paths) {
        const QString dir = QFileInfo(p).absolutePath();
        while (dir != common && !dir.startsWith(common.endsWith(u'/') ? common : common + u'/')) {
            const QString up = QFileInfo(common).absolutePath();
            if (up == common)
                break;
            common = up;
        }
    }
    contentPath = rootPath = QDir::toNativeSeparators(common);
    savePath = QDir::toNativeSeparators(QFileInfo(common).absolutePath());
}

QString CompletionCommand::networkTag(CompletedDownload::Network network)
{
    switch (network) {
    case CompletedDownload::Ed2k:    return QStringLiteral("ed2k");
    case CompletedDownload::Ed3k:    return QStringLiteral("ed3k");
    case CompletedDownload::Torrent: return QStringLiteral("bittorrent");
    case CompletedDownload::Usenet:  return QStringLiteral("usenet");
    case CompletedDownload::Hoster:  return QStringLiteral("hoster");
    case CompletedDownload::AllNetworks: break;
    }
    return {};
}

QString CompletionCommand::expand(const QString& text, const CompletedDownload& d, Target target)
{
    const auto orDash = [](const QString& hash) { return hash.isEmpty() ? QStringLiteral("-") : hash; };
    QString out;
    out.reserve(text.size());
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i] != u'%' || i + 1 >= text.size()) {
            out += text[i];
            continue;
        }
        QString value;
        switch (text[i + 1].unicode()) {
        case u'%': out += u'%'; ++i; continue;
        case u'N': value = d.name; break;
        case u'P': value = networkTag(d.network); break;
        case u'L': value = d.category; break;
        case u'F': value = d.contentPath; break;
        case u'R': value = d.rootPath; break;
        case u'D': value = d.savePath; break;
        case u'C': value = QString::number(d.files); break;
        case u'Z': value = QString::number(d.size); break;
        case u'K': value = d.id; break;
        case u'T': value = d.origin; break;
        case u'I': value = orDash(d.hashV1); break;
        case u'J': value = orDash(d.hashV2); break;
        case u'M': value = d.comment; break;
        default:
            out += text[i];
            continue;
        }
        out += cleaned(value, target);
        ++i;
    }
    return out;
}

QStringList CompletionCommand::split(const QString& command)
{
    // not QProcess::splitCommand: it drops empty arguments
    QStringList out;
    QString token;
    bool quoted = false;
    bool any = false;
    for (const QChar c : command) {
        if (c == u'"') {
            quoted = !quoted;
            any = true;
        } else if (c.isSpace() && !quoted) {
            if (any)
                out << token;
            token.clear();
            any = false;
        } else {
            token += c;
            any = true;
        }
    }
    if (any)
        out << token;
    return out;
}

CompletionCommand::Target CompletionCommand::targetOf(const QString& program)
{
    const QString name = program.section(QRegularExpression(QStringLiteral("[/\\\\]")), -1).toLower();
    const bool cmd = name.endsWith(QLatin1StringView(".bat")) || name.endsWith(QLatin1StringView(".cmd"))
        || name == QLatin1StringView("cmd") || name == QLatin1StringView("cmd.exe");
    return cmd ? Target::CmdExe : Target::Plain;
}

QString CompletionCommand::nativeArguments(const QStringList& arguments)
{
    static const QString kSpecial = QStringLiteral("&|<>^(),;=!'`\"");
    QStringList out;
    for (const QString& arg : arguments) {
        const bool quote = arg.isEmpty() || std::ranges::any_of(arg, [](QChar c) { return c.isSpace() || kSpecial.contains(c); });
        if (!quote) {
            out << arg;
            continue;
        }
        // CommandLineToArgvW: backslashes count only before a quote
        QString q = QStringLiteral("\"");
        int slashes = 0;
        for (const QChar c : arg) {
            if (c == u'\\') {
                ++slashes;
                continue;
            }
            q += QString(c == u'"' ? slashes * 2 + 1 : slashes, u'\\') + c;
            slashes = 0;
        }
        out << q + QString(slashes * 2, u'\\') + u'"';
    }
    return out.join(u' ');
}

bool CompletionCommand::start(const QString& command, const CompletedDownload& d)
{
    QStringList args = split(command);
    if (args.isEmpty())
        return false;
    // the program itself is the user's: judged before any value is in it
    const Target target = targetOf(args.first());
    for (QString& arg : args)
        arg = expand(arg, d, target);
    const QString program = args.takeFirst();

    QProcess proc;
    proc.setProgram(program);
#ifdef Q_OS_WIN
    proc.setNativeArguments(nativeArguments(args));
    proc.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* a) {
        a->flags |= CREATE_NO_WINDOW;
        a->flags &= ~DWORD(CREATE_NEW_CONSOLE | DETACHED_PROCESS);
    });
#else
    proc.setArguments(args);
    // else the program inherits the listen sockets and holds the ports
    proc.setUnixProcessParameters(QProcess::UnixProcessFlag::CloseFileDescriptors);
#endif
    proc.setStandardInputFile(QProcess::nullDevice());
    proc.setStandardOutputFile(QProcess::nullDevice());
    proc.setStandardErrorFile(QProcess::nullDevice());
    if (!proc.startDetached()) {
        logWarning(QStringLiteral("Automation: \"%1\" is complete, cannot run %2: %3").arg(d.name, program, proc.errorString()));
        return false;
    }
    logInfo(QStringLiteral("Automation: \"%1\" is complete, started %2").arg(d.name, program));
    return true;
}

} // namespace eMule
