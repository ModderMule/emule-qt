/// @file McpStdioBridge.cpp
/// @brief MCP stdio bridge — implementation.

#include "McpStdioBridge.h"

#include "app/AppConfig.h"
#include "utils/ArgStr.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QSslError>

#include <yaml-cpp/yaml.h>

#include <algorithm>

namespace eMule {

namespace {

constexpr int kTimeoutMs = 120000;   // a URL import waits for a download
constexpr int kBridgeError = -32000;

} // namespace

McpStdioBridge::Target McpStdioBridge::targetFromConfig(const QString& configDir, QString& problem)
{
    Target target;
    const QString path = configDir + QStringLiteral("/preferences.yml");
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        problem = QStringLiteral("Cannot read %1 — pass --url and --api-key").arg(path);
        return target;
    }

    try {
        const YAML::Node root = YAML::Load(file.readAll().toStdString());
        const YAML::Node ws = root["webserver"];
        if (!ws) {
            problem = QStringLiteral("%1 has no webserver section").arg(path);
            return target;
        }
        const bool https = ws["httpsEnabled"].as<bool>(false);
        const int port = ws["port"].as<int>(4711);
        QString host = QString::fromStdString(ws["listenAddress"].as<std::string>(std::string()));
        if (host.isEmpty() || host == QLatin1StringView("0.0.0.0") || host == QLatin1StringView("::"))
            host = QStringLiteral("127.0.0.1");
        else if (host.contains(u':'))
            host = u'[' + host + u']';

        target.apiKey = QByteArray::fromStdString(ws["apiKey"].as<std::string>(std::string()));
        if (https) {
            QString certPath = QString::fromStdString(ws["certPath"].as<std::string>(std::string()));
            if (!certPath.isEmpty()) {
                if (QFileInfo(certPath).isRelative())
                    certPath = QDir(configDir).filePath(certPath);
                QFile certFile(certPath);
                if (certFile.open(QIODevice::ReadOnly)) {
                    for (const QSslCertificate& cert :
                         QSslCertificate::fromData(certFile.readAll(), QSsl::Pem)) {
                        if (!cert.isNull())
                            target.pinnedCerts.append(cert);
                    }
                }
            }
        }
        target.url = QUrl(QStringLiteral("%1://%2:%3/mcp")
                              .arg(argStr(https ? QStringLiteral("https") : QStringLiteral("http")), argStr(host),
                                   argStr(port)));
        if (!ws["mcpEnabled"].as<bool>(false)) {
            problem = QStringLiteral("The MCP endpoint is switched off. Enable it in Options > "
                                     "Web Interface (or set webserver.mcpEnabled) and restart "
                                     "this bridge.");
        }
    } catch (const YAML::Exception& e) {
        problem = QStringLiteral("%1 is not readable YAML: %2").arg(path, QString::fromUtf8(e.what()));
    }
    return target;
}

McpStdioBridge::McpStdioBridge(Target target, std::function<void(const QByteArray&)> writeLine,
                               QObject* parent)
    : QObject(parent)
    , m_target(std::move(target))
    , m_writeLine(std::move(writeLine))
{
}

void McpStdioBridge::handleLine(const QByteArray& lineIn)
{
    const QByteArray line = lineIn.trimmed();
    if (line.isEmpty())
        return;

    // Only to know whether an answer is owed should the daemon not give one.
    const QJsonDocument doc = QJsonDocument::fromJson(line);
    const QJsonObject message = doc.object();
    const bool expectsReply = message.contains(QLatin1StringView("id"));
    const QJsonValue id = message.value(QLatin1StringView("id"));

    QNetworkRequest request(m_target.url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
    request.setRawHeader(QByteArrayLiteral("Accept"),
                         QByteArrayLiteral("application/json, text/event-stream"));
    request.setRawHeader(QByteArrayLiteral("Authorization"), "Bearer " + m_target.apiKey);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QString(kUserAgent + QStringLiteral(" mcp-bridge")));
    request.setTransferTimeout(kTimeoutMs);
    // Qt sends the API key along to any host a redirect names
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);

    // On HTTP version, method and tool name are mirrored into headers; over
    // stdio the client had no reason to send them. A message naming no revision
    // (an older client) goes as it is and the daemon says what it speaks.
    const QJsonObject params = message.value(QLatin1StringView("params")).toObject();
    const QString version = params.value(QLatin1StringView("_meta")).toObject()
        .value(QLatin1StringView("io.modelcontextprotocol/protocolVersion")).toString();
    if (!version.isEmpty()) {
        const auto headerValue = [](const QString& text) {
            const QByteArray utf8 = text.toUtf8();
            const bool plain = !utf8.isEmpty() && utf8 == utf8.trimmed()
                && !utf8.startsWith("=?base64?")
                && std::all_of(utf8.begin(), utf8.end(), [](char c) { return c >= 0x20 && c < 0x7f; });
            return plain ? utf8 : QByteArray("=?base64?") + utf8.toBase64() + QByteArray("?=");
        };
        const QString method = message.value(QLatin1StringView("method")).toString();
        const QByteArray verBytes = version.toLatin1();
        const bool cleanVersion = !verBytes.isEmpty()
            && std::all_of(verBytes.begin(), verBytes.end(),
                           [](char c) { return c >= 0x20 && c < 0x7f; });
        if (cleanVersion)
            request.setRawHeader(QByteArrayLiteral("MCP-Protocol-Version"), verBytes);
        request.setRawHeader(QByteArrayLiteral("Mcp-Method"), headerValue(method));
        if (method == QLatin1StringView("tools/call"))
            request.setRawHeader(QByteArrayLiteral("Mcp-Name"),
                                 headerValue(params.value(QLatin1StringView("name")).toString()));
    }

    ++m_pending;
    QNetworkReply* reply = m_nam.post(request, line);
    connect(reply, &QNetworkReply::redirected, reply, [reply, from = m_target.url](const QUrl& to) {
        const bool downgrade = from.scheme() == QLatin1StringView("https") && to.scheme() != from.scheme();
        // http -> https on the default ports stays allowed
        const auto portOf = [](const QUrl& u) { return u.port(u.scheme() == QLatin1StringView("https") ? 443 : 80); };
        const bool upgrade = from.scheme() != to.scheme() && from.port() == -1 && to.port() == -1;
        // the token goes along: another port is another service
        if (to.host() == from.host() && !downgrade && (upgrade || portOf(to) == portOf(from)))
            emit reply->redirectAllowed();
        else
            reply->abort();
    });
    if (m_target.insecureTls) {
        connect(reply, &QNetworkReply::sslErrors, reply, [reply] { reply->ignoreSslErrors(); });
    } else if (!m_target.pinnedCerts.isEmpty()) {
        connect(reply, &QNetworkReply::sslErrors, this,
                [this, reply](const QList<QSslError>& errors) {
                    const QSslCertificate peer = reply->sslConfiguration().peerCertificate();
                    if (peer.isNull() || !m_target.pinnedCerts.contains(peer))
                        return;
                    const bool allAllowed = !errors.isEmpty()
                        && std::ranges::all_of(errors, [](const QSslError& err) {
                               switch (err.error()) {
                               case QSslError::SelfSignedCertificate:
                               case QSslError::SelfSignedCertificateInChain:
                               case QSslError::CertificateUntrusted:   // Schannel's self-signed error
                               case QSslError::HostNameMismatch:
                               case QSslError::UnableToGetLocalIssuerCertificate:
                               case QSslError::UnableToVerifyFirstCertificate:
                                   return true;
                               default:
                                   return false;
                               }
                           });
                    if (allAllowed)
                        reply->ignoreSslErrors(errors);
                });
    }

    connect(reply, &QNetworkReply::finished, this, [this, reply, id, expectsReply] {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        // closed after a refused redirect
        const QByteArray body = reply->isOpen() ? reply->readAll().trimmed() : QByteArray();

        if (status == 200 && !body.isEmpty()) {
            // One line per message: compact whatever came.
            const QJsonDocument out = QJsonDocument::fromJson(body);
            m_writeLine(out.isNull() ? body : out.toJson(QJsonDocument::Compact));
        } else if (status == 202 || !expectsReply) {
            // a notification: nothing to say
        } else if ((status == 400 || status == 404) && body.startsWith('{')
                   && body.contains("\"jsonrpc\"")) {
            // the daemon's own JSON-RPC error (parse, version, method), on one line too
            const QJsonDocument out = QJsonDocument::fromJson(body);
            m_writeLine(out.isNull() ? body.simplified() : out.toJson(QJsonDocument::Compact));
        } else {
            const QString where = m_target.url.toString(QUrl::RemoveUserInfo);
            QString text;
            if (status == 401)
                text = QStringLiteral("eMuleQt refused the API key (%1)").arg(where);
            else if (status == 404 || status == 405)
                text = QStringLiteral("The MCP endpoint is switched off at %1. Enable it in "
                                      "Options > Web Interface.").arg(where);
            else if (status == 0)
                text = QStringLiteral("eMuleQt is not reachable at %1: %2. Is the daemon running?")
                           .arg(where, reply->errorString());
            else
                text = QStringLiteral("eMuleQt answered HTTP %1 at %2").arg(status).arg(where);
            this->reply(id, kBridgeError, text);
        }

        --m_pending;
        maybeFinish();
    });
}

void McpStdioBridge::inputClosed()
{
    m_inputClosed = true;
    maybeFinish();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void McpStdioBridge::reply(const QJsonValue& id, int code, const QString& message)
{
    m_writeLine(QJsonDocument(QJsonObject{
        {QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
        {QStringLiteral("id"), id},
        {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code},
                                              {QStringLiteral("message"), message}}},
    }).toJson(QJsonDocument::Compact));
}

void McpStdioBridge::maybeFinish()
{
    if (m_inputClosed && m_pending == 0)
        emit finished();
}

} // namespace eMule
