#include "pch.h"
/// @file IrcClient.cpp
/// @brief IRC protocol client implementation — replaces MFC CIrcMain + CIrcSocket.

#include "chat/IrcClient.h"
#include "chat/IrcRouting.h"
#include "chat/IrcEmuleProto.h"
#include "net/InterfacePin.h"
#include "prefs/Preferences.h"
#include "net/ProxySettings.h"
#include "utils/Log.h"

#include <QPointer>
#include <QSslError>
#include <QSslSocket>

#include <algorithm>

namespace eMule {

static constexpr auto kDefaultIrcPort = 6667;
static constexpr auto kDefaultIrcTlsPort = 6697;
static constexpr auto kIrcVersion = "(SMIRCv00.69)";

namespace {

/// Strip CR, LF, and NUL to prevent IRC command injection.
[[nodiscard]] QString sanitizeIrcLine(QString s)
{
    s.remove(u'\r');
    s.remove(u'\n');
    s.remove(QChar(0));
    return s;
}

/// Strip CR, LF, NUL, and ASCII spaces from single-token IRC parameters (nick, channel, target, key).
[[nodiscard]] QString sanitizeIrcToken(QString s)
{
    s = sanitizeIrcLine(std::move(s));
    s.remove(u' ');
    return s;
}

/// RFC 2812 channel prefixes: '#', '&', '+', '!'.
[[nodiscard]] bool isChannelName(const QString& name)
{
    if (name.isEmpty())
        return false;
    const QChar c = name.front();
    return c == u'#' || c == u'&' || c == u'+' || c == u'!';
}

} // namespace

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

IrcClient::IrcClient(QObject* parent)
    : QObject(parent)
{
}

IrcClient::~IrcClient()
{
    if (m_socket) {
        m_socket->abort();
        delete m_socket;
    }
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

void IrcClient::connectToServer(const QString& serverAddress, const QString& nick,
                                const QString& user, bool useTls)
{
    if (m_socket)
        disconnect();

    m_serverAddress = serverAddress;
    m_nick = sanitizeIrcToken(nick).left(25);
    m_user = sanitizeIrcToken(user);
    m_version = sanitizeIrcLine(QStringLiteral("eMule Qt %1").arg(QLatin1StringView(kIrcVersion)));
    m_loggedIn = false;
    m_suppressNextSocketError = false;

    // Parse host:port, [ipv6]:port, or host:+port (TLS)
    QString host = serverAddress.trimmed();
    int port = kDefaultIrcPort;
    bool tls = useTls;
    auto parsePort = [&](QString portStr) {
        const bool wantTls = portStr.startsWith(u'+');
        if (wantTls)
            portStr.remove(0, 1);
        if (portStr.isEmpty() || !std::ranges::all_of(portStr, [](QChar c) { return c.isDigit(); }))
            return false;
        bool ok = false;
        const int p = portStr.toInt(&ok);
        if (ok && p > 0 && p <= 65535) {
            port = p;
            if (wantTls)
                tls = true;
            return true;
        }
        return false;
    };

    if (host.startsWith(u'[')) {
        const auto closeIdx = host.indexOf(u']');
        if (closeIdx > 1) {
            const QString rest = host.mid(closeIdx + 1);
            host = host.mid(1, closeIdx - 1);
            if (rest.startsWith(u':'))
                parsePort(rest.mid(1));
        }
    } else if (host.count(u':') == 1) {
        const auto colonIdx = host.indexOf(u':');
        if (parsePort(host.mid(colonIdx + 1)))
            host = host.left(colonIdx);
    }

    if (port == kDefaultIrcTlsPort)
        tls = true;

    m_socket = new QSslSocket(this);
    if (tls) {
        QObject::connect(m_socket, &QSslSocket::encrypted,
                         this, &IrcClient::onSocketConnected);
        QObject::connect(m_socket, &QSslSocket::sslErrors,
                         this, [this, sock = QPointer<QSslSocket>(m_socket)](const QList<QSslError>& errors) {
                             const QString msg = errors.isEmpty()
                                 ? QStringLiteral("TLS handshake failed")
                                 : errors.first().errorString();
                             m_suppressNextSocketError = true;
                             emit socketError(msg);
                             if (sock && sock == m_socket)
                                 sock->abort();
                         });
    } else {
        QObject::connect(m_socket, &QTcpSocket::connected,
                         this, &IrcClient::onSocketConnected);
    }
    QObject::connect(m_socket, &QTcpSocket::disconnected,
                     this, &IrcClient::onSocketDisconnected);
    QObject::connect(m_socket, &QTcpSocket::readyRead,
                     this, &IrcClient::onSocketReadyRead);
    QObject::connect(m_socket, &QTcpSocket::errorOccurred,
                     this, &IrcClient::onSocketError);

    // MFC CIrcSocket: through the Proxy page's proxy
    const QNetworkProxy proxy = toNetworkProxy(thePrefs.proxySettings(), host);
    m_socket->setProxy(proxy);
    if (!InterfacePin::prepareOutgoing(*m_socket, proxy.type() != QNetworkProxy::NoProxy)) {
        logWarning(QStringLiteral("IRC: not connecting — the selected network interface is not available"));
        m_socket->deleteLater();
        m_socket = nullptr;
        return;
    }
    if (tls)
        m_socket->connectToHostEncrypted(host, static_cast<quint16>(port));
    else
        m_socket->connectToHost(host, static_cast<quint16>(port));
}

void IrcClient::disconnect()
{
    m_connected = false;
    m_loggedIn = false;
    m_suppressNextSocketError = false;
    m_readBuffer.clear();

    if (m_socket) {
        // Disconnect signals first to prevent onSocketDisconnected from
        // running during disconnectFromHost() and nullifying m_socket.
        QObject::disconnect(m_socket, nullptr, this, nullptr);
        m_socket->disconnectFromHost();
        m_socket->deleteLater();
        m_socket = nullptr;
    }

    emit disconnected();
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------

void IrcClient::sendRaw(const QString& line)
{
    if (!m_socket || m_socket->state() != QTcpSocket::ConnectedState)
        return;

    const QString clean = sanitizeIrcLine(line);
    if (clean.isEmpty())
        return;

    QByteArray data;
    if (thePrefs.ircEnableUTF8())
        data = clean.toUtf8();
    else
        data = clean.toLatin1();
    data.append("\r\n");

    m_socket->write(data);
    m_socket->flush();
    emit rawLineSent(clean);
}

void IrcClient::sendMessage(const QString& target, const QString& message)
{
    const QString cleanTarget = sanitizeIrcToken(target);
    if (cleanTarget.isEmpty())
        return;
    sendRaw(QStringLiteral("PRIVMSG %1 :%2").arg(cleanTarget, sanitizeIrcLine(message)));
}

void IrcClient::joinChannel(const QString& channel, const QString& key)
{
    const QString cleanChan = sanitizeIrcToken(channel);
    if (cleanChan.isEmpty())
        return;
    const QString cleanKey = sanitizeIrcToken(key);
    if (cleanKey.isEmpty())
        sendRaw(QStringLiteral("JOIN %1").arg(cleanChan));
    else
        sendRaw(QStringLiteral("JOIN %1 %2").arg(cleanChan, cleanKey));
}

void IrcClient::partChannel(const QString& channel, const QString& reason)
{
    const QString cleanChan = sanitizeIrcToken(channel);
    if (cleanChan.isEmpty())
        return;
    const QString cleanReason = sanitizeIrcLine(reason);
    if (cleanReason.isEmpty())
        sendRaw(QStringLiteral("PART %1").arg(cleanChan));
    else
        sendRaw(QStringLiteral("PART %1 :%2").arg(cleanChan, cleanReason));
}

void IrcClient::changeNick(const QString& newNick)
{
    const QString cleanNick = sanitizeIrcToken(newNick);
    if (cleanNick.isEmpty())
        return;
    sendRaw(QStringLiteral("NICK %1").arg(cleanNick));
}

void IrcClient::sendCtcp(const QString& target, const QString& command,
                         const QString& params)
{
    const QString cleanTarget = sanitizeIrcToken(target);
    const QString cleanCmd = sanitizeIrcToken(command);
    if (cleanTarget.isEmpty() || cleanCmd.isEmpty())
        return;
    const QString cleanParams = sanitizeIrcLine(params);
    if (cleanParams.isEmpty())
        sendRaw(QStringLiteral("PRIVMSG %1 :\001%2\001").arg(cleanTarget, cleanCmd));
    else
        sendRaw(QStringLiteral("PRIVMSG %1 :\001%2 %3\001").arg(cleanTarget, cleanCmd, cleanParams));
}

void IrcClient::requestChannelList(const QString& filter)
{
    const QString cleanFilter = sanitizeIrcToken(filter);
    if (cleanFilter.isEmpty())
        sendRaw(QStringLiteral("LIST"));
    else
        sendRaw(QStringLiteral("LIST %1").arg(cleanFilter));
}

void IrcClient::requestMode(const QString& channel)
{
    const QString cleanChan = sanitizeIrcToken(channel);
    if (cleanChan.isEmpty())
        return;
    sendRaw(QStringLiteral("MODE %1").arg(cleanChan));
}

void IrcClient::executePerform(const QString& performString)
{
    const QStringList commands = performString.split(u'|', Qt::SkipEmptyParts);
    for (QString cmd : commands) {
        cmd = cmd.trimmed();
        if (cmd.isEmpty())
            continue;
        if (cmd.startsWith(u'/'))
            cmd.remove(0, 1);

        // Convert shorthand "msg" → "privmsg"
        if (cmd.startsWith(u"msg ", Qt::CaseInsensitive))
            cmd.prepend(QStringLiteral("priv"));

        // Convert "privmsg nickserv" → "ns"
        if (cmd.startsWith(u"privmsg nickserv", Qt::CaseInsensitive)) {
            cmd.remove(0, 16);
            cmd.prepend(QStringLiteral("ns"));
        } else if (cmd.startsWith(u"privmsg chanserv", Qt::CaseInsensitive)) {
            cmd.remove(0, 16);
            cmd.prepend(QStringLiteral("cs"));
        }

        sendRaw(cmd);
    }
}

// ---------------------------------------------------------------------------
// Socket event handlers
// ---------------------------------------------------------------------------

void IrcClient::onSocketConnected()
{
    m_connected = true;
    m_suppressNextSocketError = false;
    emit connected();

    // Send login sequence: USER + NICK (matching MFC CIrcMain::SendLogin)
    if (m_user.isEmpty())
        m_user = m_nick;
    sendRaw(QStringLiteral("USER %1 8 * :%2").arg(m_user, m_version));
    sendRaw(QStringLiteral("NICK %1").arg(m_nick));
}

void IrcClient::onSocketDisconnected()
{
    m_connected = false;
    m_loggedIn = false;
    m_readBuffer.clear();

    m_socket->deleteLater();
    m_socket = nullptr;

    emit disconnected();
}

void IrcClient::onSocketReadyRead()
{
    // an IRC line has 512 bytes (8 KiB with tags): no server sends this much
    constexpr qsizetype kMaxLine = 64 * 1024;
    m_readBuffer.append(m_socket->readAll());

    // Process complete lines (terminated by \n), rejecting any line exceeding kMaxLine
    qsizetype idx;
    while ((idx = m_readBuffer.indexOf('\n')) >= 0) {
        if (idx > kMaxLine) {
            m_readBuffer.clear();
            emit socketError(QStringLiteral("Line too long"));
            if (m_socket)
                m_socket->abort();
            return;
        }

        QByteArray rawLine = m_readBuffer.left(idx);
        m_readBuffer.remove(0, idx + 1);

        // Strip trailing \r
        if (!rawLine.isEmpty() && rawLine.back() == '\r')
            rawLine.chop(1);

        if (rawLine.isEmpty())
            continue;

        QString line;
        if (thePrefs.ircEnableUTF8())
            line = QString::fromUtf8(rawLine);
        else
            line = QString::fromLatin1(rawLine);

        processLine(line);
        if (!m_socket)
            return;
    }

    if (m_readBuffer.size() > kMaxLine && m_socket) {
        m_readBuffer.clear();
        emit socketError(QStringLiteral("Line too long"));
        if (m_socket)
            m_socket->abort();
    }
}

void IrcClient::onSocketError()
{
    if (m_suppressNextSocketError) {
        m_suppressNextSocketError = false;
        return;
    }
    if (m_socket)
        emit socketError(m_socket->errorString());
}

// ---------------------------------------------------------------------------
// Message processing
// ---------------------------------------------------------------------------

void IrcClient::processLine(const QString& line)
{
    emit rawLineReceived(line);

    // Handle PING directly (no prefix, must respond quickly)
    if (line.startsWith(u"PING ", Qt::CaseInsensitive)) {
        QString reply = line;
        reply.replace(0, 4, QStringLiteral("PONG"));
        sendRaw(reply);
        emit pingPong();
        return;
    }

    // Handle ERROR
    if (line.startsWith(u"ERROR", Qt::CaseInsensitive)) {
        emit statusMessage(line);
        return;
    }

    const IrcMessage msg = IrcMessage::parse(line);
    if (!msg.isValid())
        return;

    dispatchMessage(msg);
}

void IrcClient::dispatchMessage(const IrcMessage& msg)
{
    const QString cmd = msg.command.toUpper();

    if (cmd == u"PING") {
        const QString token = msg.params.value(0);
        sendRaw(token.isEmpty() ? QStringLiteral("PONG")
                                : QStringLiteral("PONG :%1").arg(sanitizeIrcLine(token)));
        emit pingPong();
        return;
    }

    if (cmd == u"PRIVMSG") {
        handlePrivMsg(msg);
        return;
    }

    if (cmd == u"JOIN") {
        const QString channel = msg.params.isEmpty() ? QString()
            : (msg.params[0].startsWith(u':') ? msg.params[0].mid(1) : msg.params[0]);
        emit userJoined(channel, msg.nickname);
        return;
    }

    if (cmd == u"PART") {
        const QString channel = msg.params.value(0);
        const QString reason = msg.params.value(1);
        emit userParted(channel, msg.nickname, reason);
        return;
    }

    if (cmd == u"QUIT") {
        const QString reason = msg.params.value(0);
        emit userQuit(msg.nickname, reason);
        return;
    }

    if (cmd == u"NICK") {
        QString newNick = msg.params.value(0);
        if (newNick.startsWith(u':'))
            newNick.remove(0, 1);
        const QString oldNick = msg.nickname;
        if (oldNick == m_nick)
            m_nick = newNick;
        emit nickChanged(oldNick, newNick);
        return;
    }

    if (cmd == u"KICK") {
        const QString channel = msg.params.value(0);
        const QString kicked = msg.params.value(1);
        const QString reason = msg.params.value(2);
        emit userKicked(channel, kicked, msg.nickname, reason);
        return;
    }

    if (cmd == u"TOPIC") {
        const QString channel = msg.params.value(0);
        const QString topic = msg.params.value(1);
        emit topicChanged(channel, msg.nickname, topic);
        return;
    }

    if (cmd == u"MODE") {
        const QString target = msg.params.value(0);
        // Collect remaining params as modes + params string
        QString modes;
        QString modeParams;
        if (msg.params.size() > 1)
            modes = msg.params[1];
        if (msg.params.size() > 2) {
            QStringList rest;
            for (int i = 2; i < msg.params.size(); ++i)
                rest.append(msg.params[i]);
            modeParams = rest.join(u' ');
        }
        emit modeChanged(target, msg.nickname, modes, modeParams);
        return;
    }

    if (cmd == u"NOTICE") {
        const QString target = msg.params.value(0);
        const QString message = msg.params.value(1);
        const QString source = msg.nickname.isEmpty() ? msg.prefix : msg.nickname;
        emit noticeReceived(source, target, message);
        return;
    }

    // Numeric commands
    if (msg.isNumeric()) {
        handleNumeric(msg);
        return;
    }

    // Unhandled — emit as status
    emit statusMessage(msg.command + u' ' + msg.params.join(u' '));
}

void IrcClient::handlePrivMsg(const IrcMessage& msg)
{
    if (msg.params.size() < 2)
        return;

    QString target = msg.params[0];
    QString message = msg.params[1];

    // Determine if private message (target is our nick) or channel
    if (!isChannelName(target))
        target = msg.nickname;

    // Check for CTCP (starts with \001)
    if (message.startsWith(u'\001') && message.endsWith(u'\001')) {
        message = message.mid(1, message.size() - 2);

        if (message.startsWith(u"ACTION ", Qt::CaseInsensitive)) {
            emit actionReceived(target, msg.nickname, message.mid(7));
            return;
        }

        // eMule's own messages go out whole: their fields are bar separated and
        // case matters (a link), so the command/params split below would spoil them
        if (IrcEmuleProto::isEmuleProto(message)) {
            const QString userHost = msg.host.isEmpty()
                ? QString() : msg.user + u'@' + msg.host;
            emit emuleProtoReceived(msg.nickname, message, userHost);
            return;
        }

        // Parse CTCP command and params
        const auto spaceIdx = message.indexOf(u' ');
        QString ctcpCmd;
        QString ctcpParams;
        if (spaceIdx >= 0) {
            ctcpCmd = message.left(spaceIdx).toUpper();
            ctcpParams = message.mid(spaceIdx + 1);
        } else {
            ctcpCmd = message.toUpper();
        }

        if (ctcpCmd == u"SOUND") {
            emit soundReceived(target, msg.nickname, ctcpParams);
            return;
        }

        // Auto-respond to VERSION (rate-limited)
        if (ctcpCmd == u"VERSION" && allowCtcpAutoReply()) {
            const QString replyNick = sanitizeIrcToken(msg.nickname);
            if (!replyNick.isEmpty()) {
                sendRaw(QStringLiteral("NOTICE %1 :\001VERSION %2\001")
                            .arg(replyNick, m_version));
            }
        }

        // Auto-respond to PING (CTCP ping, rate-limited)
        if (ctcpCmd == u"PING" && allowCtcpAutoReply()) {
            const QString replyNick = sanitizeIrcToken(msg.nickname);
            if (!replyNick.isEmpty()) {
                sendRaw(QStringLiteral("NOTICE %1 :\001PING %2\001")
                            .arg(replyNick, sanitizeIrcLine(ctcpParams.left(64))));
            }
        }

        emit ctcpRequestReceived(msg.nickname, ctcpCmd, ctcpParams);
        return;
    }

    // Normal message
    if (isChannelName(target))
        emit channelMessageReceived(target, msg.nickname, message);
    else
        emit privateMessageReceived(msg.nickname, message);
}

bool IrcClient::allowCtcpAutoReply()
{
    constexpr int kMaxTokens = 3;
    constexpr qint64 kRefillIntervalMs = 3000;
    if (!m_ctcpRefillTimer.isValid()) {
        m_ctcpRefillTimer.start();
        m_ctcpLastRefillMs = 0;
    } else {
        const qint64 nowMs = m_ctcpRefillTimer.elapsed();
        if (nowMs > m_ctcpLastRefillMs) {
            const qint64 added = (nowMs - m_ctcpLastRefillMs) / kRefillIntervalMs;
            if (added > 0) {
                m_ctcpReplyTokens = std::min(kMaxTokens, m_ctcpReplyTokens + static_cast<int>(added));
                m_ctcpLastRefillMs += added * kRefillIntervalMs;
            }
        }
    }
    if (m_ctcpReplyTokens <= 0)
        return false;
    --m_ctcpReplyTokens;
    return true;
}

void IrcClient::handleNumeric(const IrcMessage& msg)
{
    const int code = msg.numericCode();

    // Skip the first param (usually our nick) to get the payload
    QString payload;
    if (msg.params.size() > 1) {
        QStringList rest = msg.params.mid(1);
        payload = rest.join(u' ');
    } else if (!msg.params.isEmpty()) {
        payload = msg.params[0];
    }

    switch (code) {
    // RPL_WELCOME (001) — successfully registered
    case 1:
        m_loggedIn = true;
        emit loggedIn();
        emit statusMessage(payload);
        return;

    // RPL_YOURHOST (002), RPL_CREATED (003), RPL_MYINFO (004)
    case 2:
    case 3:
    case 4:
        emit statusMessage(payload);
        return;

    // RPL_ISUPPORT (005) — server capabilities
    case 5:
        m_modes.applyIsupport(payload);   // PREFIX and CHANMODES (MFC IrcMain.cpp:525-565)
        emit serverNumeric(code, payload);
        emit statusMessage(payload);
        return;

    // RPL_LISTSTART (321)
    case 321:
        emit channelListStarted();
        emit statusMessage(QStringLiteral("Start of /LIST"));
        return;

    // RPL_LIST (322) — "<channel> <# visible> :<topic>"
    case 322:
        if (msg.params.size() >= 3) {
            const QString& channel = msg.params[1];
            const int userCount = msg.params[2].toInt();
            const QString topic = msg.params.size() > 3 ? msg.params[3] : QString();
            if (channel.startsWith(u'#'))
                emit channelListed(channel, userCount, topic);
        }
        return;

    // RPL_LISTEND (323)
    case 323:
        emit channelListFinished();
        return;

    // RPL_TOPIC (332) — "<channel> :<topic>"
    case 332:
        if (msg.params.size() >= 3) {
            const QString& channel = msg.params[1];
            const QString& topic = msg.params[2];
            emit topicChanged(channel, {}, topic);
        }
        return;

    // RPL_NAMREPLY (353) — "( "=" / "*" / "@" ) <channel> :nicks"
    case 353:
        if (msg.params.size() >= 3) {
            // params: [our nick,] <type>, <channel>, <nicks>
            // After skipping our nick (first param is handled by payload skip)
            // Find the channel (starts with #)
            QString channel;
            QString nickStr;
            for (int i = 1; i < msg.params.size(); ++i) {
                if (msg.params[i].startsWith(u'#'))
                    channel = msg.params[i];
                else if (i == msg.params.size() - 1)
                    nickStr = msg.params[i]; // trailing param = nick list
            }
            if (!channel.isEmpty() && !nickStr.isEmpty()) {
                const QStringList nicks = nickStr.split(u' ', Qt::SkipEmptyParts);
                emit namesReceived(channel, nicks);
            }
        }
        return;

    // RPL_ENDOFNAMES (366) — "<channel> :End of NAMES list"
    case 366:
        if (msg.params.size() >= 2) {
            const QString& channel = msg.params[1];
            emit namesFinished(channel);
            // Request channel mode (matching MFC behavior)
            requestMode(channel);
        }
        return;

    // ERR_NICKNAMEINUSE (433)
    case 433:
        emit serverNumeric(code, payload);   // the error line
        emit nickInUse(msg.params.value(1));
        return;

    // RPL_CHANNELMODEIS (324) — "<channel> <mode> <mode params>"
    case 324:
        if (msg.params.size() >= 3) {
            const QString& channel = msg.params[1];
            const QString& modes = msg.params[2];
            QString modeParams;
            if (msg.params.size() > 3) {
                QStringList rest = msg.params.mid(3);
                modeParams = rest.join(u' ');
            }
            emit modeChanged(channel, {}, modes, modeParams);
        }
        return;

    default:
        break;
    }

    // Whois replies and errors are placed by the listener (IrcRouting); the rest is
    // a Status line.
    emit serverNumeric(code, payload);
    if (IrcRouting::numericRoute(code) == IrcRouting::NumericRoute::Status)
        emit statusMessage(payload);
}

} // namespace eMule
