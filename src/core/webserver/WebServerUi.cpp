#include "pch.h"
/// @file WebServerUi.cpp
/// @brief Web UI pages MFC never had: ed3k, Messages, Scheduler and Add Link; the header's
///        speed menu and status poll (live speeds, notifications); the app manifest.

#include "webserver/WebServer.h"
#include "webserver/ApiBackend.h"
#include "webserver/WebSessionManager.h"
#include "webserver/WebTemplateEngine.h"

#include "app/AppContext.h"
#include "app/CoreOps.h"
#include "app/TranslationRouter.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/Collection.h"
#include "files/CollectionFile.h"
#include "files/PartFile.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "net/Address.h"
#include "net/EMSocket.h"
#include "prefs/PreferenceSchema.h"
#include "prefs/Preferences.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "stats/Statistics.h"
#include "transfer/DownloadQueue.h"
#include "transfer/Scheduler.h"
#include "utils/ArgStr.h"
#include "utils/CoreConnectScript.h"
#include "utils/OtherFunctions.h"
#include "utils/StringUtils.h"
#include "utils/UsenetDisplay.h"

#include <QCborArray>
#include <QCborMap>
#include <QDir>
#include <QHash>
#include <QHostAddress>
#include <QHttpServerRequest>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QTemporaryFile>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <optional>

namespace eMule {

namespace {

using L = QLatin1StringView;

[[nodiscard]] QString htmlText(const QString& s)
{
    return WebTemplateEngine::htmlEscape(s);
}

[[nodiscard]] QHttpServerResponse uiJsonError(int code, const QString& message)
{
    return QHttpServerResponse(QJsonObject{{QStringLiteral("error"),
                                            QJsonObject{{QStringLiteral("code"), code},
                                                        {QStringLiteral("message"), message}}}},
                               static_cast<QHttpServerResponse::StatusCode>(code));
}

/// The core's IPC listener is out of reach for other computers. A name is taken as reachable:
/// looking it up would hold up the page.
[[nodiscard]] bool ipcLocalOnly(const QString& listenAddress)
{
    const QString v = listenAddress.trimmed();
    return v.isEmpty() || v.compare(u"localhost", Qt::CaseInsensitive) == 0 || QHostAddress(v).isLoopback();
}

/// "12.3" for a percentage bar.
[[nodiscard]] QString pctText(qint64 done, qint64 size)
{
    const double pct = size > 0 ? 100.0 * double(qBound<qint64>(0, done, size)) / double(size) : 0.0;
    return QString::number(pct, 'f', 1);
}

/// A one-shot notice, emptied as it is shown.
[[nodiscard]] QString takeNotice(QString& notice, bool failed)
{
    return notice.isEmpty() ? QString()
        : QStringLiteral("<p id=\"ui-notice\" class=\"ui-notice%1\">%2</p>")
              .arg(failed ? QStringLiteral(" failed") : QString(), htmlText(std::exchange(notice, {})));
}

/// Non-empty trimmed lines of the `links` field, plus a single `link`.
[[nodiscard]] QStringList formLinks(const QUrlQuery& form)
{
    QStringList out;
    const QString text = form.queryItemValue(QStringLiteral("links"), QUrl::FullyDecoded) + u'\n'
                         + form.queryItemValue(QStringLiteral("link"), QUrl::FullyDecoded);
    for (const QString& line : text.split(QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts))
        if (const QString t = line.trimmed(); !t.isEmpty())
            out << t;
    return out;
}

// --- ed3k -------------------------------------------------------------------

[[nodiscard]] bool isEd3kRoot(const QString& id)
{
    static const QRegularExpression hex(QStringLiteral("^[0-9a-fA-F]{64}$"));
    return hex.match(id).hasMatch();
}

/// Ed3kDownloadInfo::State as a filter key; index = wire value.
[[nodiscard]] QString ed3kStateKey(int state)
{
    static const QStringList keys{QStringLiteral("downloading"), QStringLiteral("paused"),
                                  QStringLiteral("hashing"), QStringLiteral("complete"),
                                  QStringLiteral("error")};
    return keys.value(state, QStringLiteral("waiting"));
}

[[nodiscard]] QString ed3kStateText(int state)
{
    switch (state) {
    case 0: return WebServer::tr("Downloading");
    case 1: return WebServer::tr("Paused");
    case 2: return WebServer::tr("Verifying");
    case 3: return WebServer::tr("Complete");
    case 4: return WebServer::tr("Failed");
    default: return {};
    }
}

/// eMule's kPr* as ed3k downloads take them: 0 low, 1 normal, 2 high, 3 very high, 4 very low.
[[nodiscard]] QString ed3kPriorityText(int priority)
{
    switch (priority) {
    case 0: return WebServer::tr("Low");
    case 2: return WebServer::tr("High");
    case 3: return WebServer::tr("Very High");
    case 4: return WebServer::tr("Very Low");
    default: return WebServer::tr("Normal");
    }
}

[[nodiscard]] QString fileTypeToken(const QString& name)
{
    const QString ext = name.section(u'.', -1).toLower();
    static const QStringList video{QStringLiteral("avi"), QStringLiteral("mkv"), QStringLiteral("mp4"),
                                   QStringLiteral("mov"), QStringLiteral("wmv"), QStringLiteral("mpg"),
                                   QStringLiteral("webm"), QStringLiteral("ts")};
    static const QStringList audio{QStringLiteral("mp3"), QStringLiteral("flac"), QStringLiteral("ogg"),
                                   QStringLiteral("wav"), QStringLiteral("m4a"), QStringLiteral("opus")};
    static const QStringList archive{QStringLiteral("zip"), QStringLiteral("rar"), QStringLiteral("7z"),
                                     QStringLiteral("gz"), QStringLiteral("tar"), QStringLiteral("bz2"),
                                     QStringLiteral("tgz"), QStringLiteral("tbz2"), QStringLiteral("xz"),
                                     QStringLiteral("txz")};
    static const QStringList picture{QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
                                     QStringLiteral("gif"), QStringLiteral("webp")};
    static const QStringList doc{QStringLiteral("pdf"), QStringLiteral("doc"), QStringLiteral("docx"),
                                 QStringLiteral("txt"), QStringLiteral("epub")};
    if (video.contains(ext)) return QStringLiteral("video");
    if (audio.contains(ext)) return QStringLiteral("audio");
    if (archive.contains(ext)) return QStringLiteral("archive");
    if (picture.contains(ext)) return QStringLiteral("picture");
    if (doc.contains(ext)) return QStringLiteral("document");
    if (ext == u"iso" || ext == u"bin" || ext == u"nrg") return QStringLiteral("cdimage");
    if (ext == u"exe" || ext == u"msi" || ext == u"dmg") return QStringLiteral("program");
    return QStringLiteral("other");
}

// --- Scheduler --------------------------------------------------------------

/// What a rule's action takes as value
enum class SchedValue { Rate, Count, Category, None };
struct SchedActionInfo {
    int id;
    const char* name;
    SchedValue value;
};
/// The GUI's list (OptionsDialog kSchedActions), same English words
constexpr SchedActionInfo kSchedActions[] = {
    {1, QT_TRANSLATE_NOOP("eMule::WebServer", "Upload Limit"), SchedValue::Rate},
    {2, QT_TRANSLATE_NOOP("eMule::WebServer", "Download Limit"), SchedValue::Rate},
    {3, QT_TRANSLATE_NOOP("eMule::WebServer", "Source Limit"), SchedValue::Count},
    {4, QT_TRANSLATE_NOOP("eMule::WebServer", "Con/5sec Limit"), SchedValue::Count},
    {5, QT_TRANSLATE_NOOP("eMule::WebServer", "Max Connections"), SchedValue::Count},
    {6, QT_TRANSLATE_NOOP("eMule::WebServer", "Stop Category"), SchedValue::Category},
    {7, QT_TRANSLATE_NOOP("eMule::WebServer", "Resume Category"), SchedValue::Category},
    {32, QT_TRANSLATE_NOOP("eMule::WebServer", "Usenet: Pause"), SchedValue::None},
    {33, QT_TRANSLATE_NOOP("eMule::WebServer", "Usenet: Resume"), SchedValue::None},
    {34, QT_TRANSLATE_NOOP("eMule::WebServer", "Usenet: Download Limit"), SchedValue::Rate},
    {35, QT_TRANSLATE_NOOP("eMule::WebServer", "Usenet: Pause Category"), SchedValue::Category},
    {36, QT_TRANSLATE_NOOP("eMule::WebServer", "Usenet: Resume Category"), SchedValue::Category},
    {37, QT_TRANSLATE_NOOP("eMule::WebServer", "BitTorrent: Pause"), SchedValue::None},
    {38, QT_TRANSLATE_NOOP("eMule::WebServer", "BitTorrent: Resume"), SchedValue::None},
    {39, QT_TRANSLATE_NOOP("eMule::WebServer", "BitTorrent: Download Limit"), SchedValue::Rate},
    {40, QT_TRANSLATE_NOOP("eMule::WebServer", "BitTorrent: Upload Limit"), SchedValue::Rate},
};

[[nodiscard]] const SchedActionInfo* schedAction(int id)
{
    for (const SchedActionInfo& info : kSchedActions)
        if (info.id == id)
            return &info;
    return nullptr;
}

[[nodiscard]] QString schedDayText(int day)
{
    switch (day) {
    case 1: return WebServer::tr("Monday");
    case 2: return WebServer::tr("Tuesday");
    case 3: return WebServer::tr("Wednesday");
    case 4: return WebServer::tr("Thursday");
    case 5: return WebServer::tr("Friday");
    case 6: return WebServer::tr("Saturday");
    case 7: return WebServer::tr("Sunday");
    case 8: return WebServer::tr("Mon-Fri");
    case 9: return WebServer::tr("Mon-Sat");
    case 10: return WebServer::tr("Sat-Sun");
    default: return WebServer::tr("Daily");
    }
}

[[nodiscard]] QString hhmm(time_t t)
{
    return QDateTime::fromSecsSinceEpoch(t).time().toString(QStringLiteral("HH:mm"));
}

/// Stops the scheduler, runs @p change, saves, and starts it again (IPC SaveSchedules).
template <typename F>
void changeSchedules(Preferences& prefs, F&& change)
{
    if (!theApp.scheduler)
        return;
    theApp.scheduler->stop();
    std::forward<F>(change)(*theApp.scheduler);
    theApp.scheduler->saveToFile(prefs.configDir());
    if (prefs.schedulerEnabled())
        theApp.scheduler->check(true);
    prefs.saveInBackground();
}

} // namespace

// ---------------------------------------------------------------------------
// Shared
// ---------------------------------------------------------------------------

void WebServer::noteChatMessage(const QString& userHash, const QString& name, const QString& text, bool incoming)
{
    m_chatLog.push_back({userHash.toUpper(), name, text, QDateTime::currentDateTime(), incoming});
    if (incoming)
        ++m_chatIncoming;
    if (qsizetype(m_chatLog.size()) > kChatLogMax)
        m_chatLog.erase(m_chatLog.begin(), m_chatLog.begin() + (qsizetype(m_chatLog.size()) - kChatLogMax));
}

QString WebServer::downloadStatusText(const QString& statusKey)
{
    if (statusKey == u"downloading") return tr("Downloading");
    if (statusKey == u"paused") return tr("Paused");
    if (statusKey == u"stopped") return tr("Stopped");
    if (statusKey == u"complete") return tr("Complete");
    if (statusKey == u"error") return tr("Error");
    if (statusKey == u"hashing") return tr("Hashing");
    return tr("Waiting");
}

QString WebServer::priorityText(uint8 priority, bool isAuto)
{
    if (isAuto)
        return tr("Auto");
    switch (priority) {
    case kPrVeryLow:  return tr("Very Low");
    case kPrLow:      return tr("Low");
    case kPrHigh:     return tr("High");
    case kPrVeryHigh: return tr("Release");
    default:          return tr("Normal");
    }
}

void WebServer::addUiHeaderVars(QHash<QString, QString>& vars, bool isAdmin)
{
    // Remote GUI dialog; a guest's page learns nothing of it
    vars[QStringLiteral("IpcPort")] = isAdmin && m_preferences ? QString::number(m_preferences->ipcPort()) : QString();
    vars[QStringLiteral("IpcPrefsFile")] = isAdmin && m_preferences
        ? htmlText(QDir::toNativeSeparators(m_preferences->filePath())) : QString();
    vars[QStringLiteral("IpcLocalOnly")] = isAdmin && m_preferences
        && ipcLocalOnly(m_preferences->ipcListenAddress()) ? QStringLiteral("1") : QStringLiteral("0");
    if (m_preferences) {
        vars[QStringLiteral("LimitDown")] = QString::number(m_preferences->configuredMaxDownload());
        vars[QStringLiteral("LimitUp")] = QString::number(m_preferences->configuredMaxUpload());
        vars[QStringLiteral("CapDown")] = QString::number(m_preferences->maxGraphDownloadRate());
        vars[QStringLiteral("CapUp")] = QString::number(m_preferences->maxGraphUploadRate());
        vars[QStringLiteral("AltSpeed")] = m_preferences->altSpeed() ? QStringLiteral("1") : QStringLiteral("0");
    }
    // one-shot: the page after the action shows it, the live poll after that no more
    vars[QStringLiteral("UiNotice")] = takeNotice(notices().ui, notices().uiFailed);
    // unread: the page script counts from the last visit of the Messages page
    vars[QStringLiteral("ChatIn")] = QString::number(m_chatIncoming);
    vars[QStringLiteral("Ed3kTabHidden")] =
        m_ed3kBackend && m_ed3kBackend->available() ? QString() : QStringLiteral("hidden");
}

QHttpServerResponse WebServer::handleRemoteGuiScript(const QHttpServerRequest& request)
{
    const WebSessionCheck ses = webSession(request);
    const TranslationRouter::Scope language(m_translations, webLanguage(ses.id));
    if (!ses.valid)
        return uiJsonError(401, tr("Session expired — log in again"));
    if (!ses.admin)
        return uiJsonError(403, tr("Admin login required"));

    using Script = CoreConnectScript;
    const QUrlQuery query(request.url());
    const QString os = query.queryItemValue(QStringLiteral("os"));
    const auto target = os == u"windows" ? Script::Target::Windows
                      : os == u"macos"   ? Script::Target::MacOS
                                         : Script::Target::Linux;
    if (target == Script::Target::Linux && os != u"linux")
        return uiJsonError(400, QStringLiteral("os: windows, macos or linux"));
    const QString host = Script::normalizedHost(query.queryItemValue(QStringLiteral("host"), QUrl::FullyDecoded));
    if (!Script::isValidHost(host))
        return uiJsonError(400, tr("Not a valid IP address or domain."));
    const uint port = query.queryItemValue(QStringLiteral("port")).toUInt();
    if (port == 0 || port > 65535)
        return uiJsonError(400, tr("Not a valid port."));

    // no token, no program path: this computer's means nothing on the other one
    const QByteArray bytes = Script::generate(Script::kindOf(target),
                                              {.host = host, .port = static_cast<uint16_t>(port), .token = {}, .appPath = {}});
    QString script = QString::fromUtf8(bytes);
    if (target == Script::Target::Windows && !script.startsWith(QChar(0xFEFF)))
        script.prepend(QChar(0xFEFF));   // fromUtf8 drops the BOM PowerShell 5.1 needs
    return QHttpServerResponse(QJsonObject{{QStringLiteral("name"), Script::suggestedFileName(host, target)},
                                           {QStringLiteral("script"), script}});
}

QHttpServerResponse WebServer::webManifest()
{
    const QJsonObject manifest{
        {QStringLiteral("name"), QStringLiteral("eMule Qt Web Control")},
        {QStringLiteral("short_name"), QStringLiteral("eMule")},
        {QStringLiteral("start_url"), QStringLiteral("/?w=transfer")},
        {QStringLiteral("scope"), QStringLiteral("/")},
        {QStringLiteral("display"), QStringLiteral("standalone")},
        {QStringLiteral("background_color"), QStringLiteral("#005784")},
        {QStringLiteral("theme_color"), QStringLiteral("#003C6E")},
        {QStringLiteral("icons"), QJsonArray{
            QJsonObject{{QStringLiteral("src"), QStringLiteral("app-icon-192.png")},
                        {QStringLiteral("sizes"), QStringLiteral("192x192")},
                        {QStringLiteral("type"), QStringLiteral("image/png")}},
            QJsonObject{{QStringLiteral("src"), QStringLiteral("app-icon-512.png")},
                        {QStringLiteral("sizes"), QStringLiteral("512x512")},
                        {QStringLiteral("type"), QStringLiteral("image/png")}},
        }},
        // an installed app opens magnet links on the Add Link page (Chromium)
        {QStringLiteral("protocol_handlers"), QJsonArray{
            QJsonObject{{QStringLiteral("protocol"), QStringLiteral("magnet")},
                        {QStringLiteral("url"), QStringLiteral("/?w=addlink&link=%s")}},
        }},
    };
    QHttpServerResponse resp(QByteArrayLiteral("application/manifest+json"),
                             QJsonDocument(manifest).toJson(QJsonDocument::Compact));
    return resp;
}

QHttpServerResponse WebServer::handleUiStatus(const QHttpServerRequest& request)
{
    const WebSessionCheck ses = webSession(request);
    if (!ses.valid)
        return uiJsonError(401, QStringLiteral("Session expired"));

    QJsonObject out;
    if (m_statistics) {
        out.insert(L("down"), QString::number(m_statistics->rateDown(), 'f', 1));
        out.insert(L("up"), QString::number(m_statistics->rateUp(), 'f', 1));
    }
    if (m_preferences) {
        out.insert(L("limitDown"), qint64(m_preferences->configuredMaxDownload()));
        out.insert(L("limitUp"), qint64(m_preferences->configuredMaxUpload()));
        out.insert(L("altSpeed"), m_preferences->altSpeed());
    }
    if (m_serverConnect)
        out.insert(L("server"), m_serverConnect->currentServer() ? m_serverConnect->currentServer()->name()
                                                                 : tr("Not connected"));
    out.insert(L("chatIn"), qint64(m_chatIncoming));

    // Finished and failed downloads of every network: the page notifies the new ones.
    // [key, name]; keys stay stable while the download is listed.
    QJsonArray done, failed;
    constexpr qsizetype kMax = 1000;
    const auto add = [&](QJsonArray& list, const QString& key, const QString& name) {
        if (list.size() < kMax)
            list.append(QJsonArray{key, name});
    };
    if (m_downloadQueue) {
        for (const auto* file : m_downloadQueue->files()) {
            if (file->status() == PartFileStatus::Complete)
                add(done, QStringLiteral("e:") + md4str(file->fileHash()), file->fileName());
            else if (file->status() == PartFileStatus::Error && file->missingFolder().isEmpty())   // unplugged: no failure
                add(failed, QStringLiteral("e:") + md4str(file->fileHash()), file->fileName());
        }
    }
    if (m_ed3kBackend && m_ed3kBackend->available()) {
        for (const QCborValue& v : m_ed3kBackend->downloads()) {
            const QCborMap r = v.toMap();
            const auto state = r.value(L("state")).toInteger();
            const QString key = QStringLiteral("3:") + r.value(L("root")).toString();
            if (state == 3)
                add(done, key, r.value(L("name")).toString());
            else if (state == 4 && r.value(L("missing")).toString().isEmpty())
                add(failed, key, r.value(L("name")).toString());
        }
    }
    if (m_torrentBackend && m_torrentBackend->running()) {
        for (const QCborValue& v : m_torrentBackend->torrents()) {
            const QCborMap r = v.toMap();
            const QString key = QStringLiteral("t:") + r.value(L("id")).toString();
            const auto state = r.value(L("state")).toInteger();
            if (!r.value(L("error")).toString().isEmpty())
                add(failed, key, r.value(L("name")).toString());
            else if (state == 4 || state == 5)
                add(done, key, r.value(L("name")).toString());
        }
    }
    if (usenetAvailable()) {
        for (const QCborValue& v : m_usenetBackend->queue()) {
            const QCborMap r = v.toMap();
            const QString key = QStringLiteral("u:") + r.value(L("id")).toString();
            const auto status = r.value(L("status")).toInteger();
            if (status == UsenetWireStatus::Complete)
                add(done, key, r.value(L("name")).toString());
            else if (status == UsenetWireStatus::Failed)
                add(failed, key, r.value(L("name")).toString());
        }
    }
    if (m_hosterBackend && m_hosterBackend->available()) {
        for (const QCborValue& v : m_hosterBackend->items()) {
            const QCborMap r = v.toMap();
            const QString key = QStringLiteral("h:") + QString::number(r.value(L("id")).toInteger());
            QString name = r.value(L("name")).toString();
            if (name.isEmpty())
                name = r.value(L("url")).toString();
            const auto state = r.value(L("state")).toInteger();
            if (state == 8)
                add(done, key, name);
            else if (state == 12)
                add(failed, key, name);
        }
    }
    out.insert(L("done"), done);
    out.insert(L("failed"), failed);
    return QHttpServerResponse(out);
}

// ---------------------------------------------------------------------------
// Speed menu
// ---------------------------------------------------------------------------

void WebServer::webSpeedAction(const QUrlQuery& form)
{
    if (!m_preferences)
        return;
    bool okDown = false, okUp = false;
    const uint down = form.queryItemValue(QStringLiteral("maxdown")).toUInt(&okDown);
    const uint up = form.queryItemValue(QStringLiteral("maxup")).toUInt(&okUp);
    const bool hasAlt = form.hasQueryItem(QStringLiteral("alt"));
    const bool alt = form.queryItemValue(QStringLiteral("alt")) == u"1";
    // same bounds as the Options form
    if ((form.hasQueryItem(QStringLiteral("maxdown")) && (!okDown || down > 1'000'000))
        || (form.hasQueryItem(QStringLiteral("maxup")) && (!okUp || up > 1'000'000))) {
        notices().uiFailed = true;
        notices().ui = tr("Nothing was saved: a value is missing or out of range.");
        return;
    }
    PrefChanges changes;
    if (okDown)
        changes.append({QStringLiteral("maxDownload"), qint64{down}});
    if (okUp)
        changes.append({QStringLiteral("maxUpload"), qint64{up}});
    if (hasAlt)
        changes.append({QStringLiteral("altSpeed"), alt});
    if (changes.isEmpty())
        return;

    if (m_apiBackend) {
        const ApiBackend::PrefApplyReport report = m_apiBackend->applyPreferences(changes);
        notices().uiFailed = !report.status.ok();
        notices().ui = notices().uiFailed ? tr("Not saved: %1").arg(report.status.message)
                                      : tr("Speed limits changed.");
        return;
    }
    // No daemon behind it (tests): store only
    if (okDown)
        m_preferences->setMaxDownload(down);
    if (okUp)
        m_preferences->setMaxUpload(up);
    if (hasAlt)
        m_preferences->setAltSpeed(alt);
    notices().uiFailed = false;
    notices().ui = tr("Speed limits changed.");
}

// ---------------------------------------------------------------------------
// Add Link page, drag and drop, paste
// ---------------------------------------------------------------------------

QString WebServer::buildAddLinkPage(bool isAdmin, const QUrlQuery& query)
{
    QHash<QString, QString> vars;
    vars[QStringLiteral("AddLinkText")] = htmlText(query.queryItemValue(QStringLiteral("link"), QUrl::FullyDecoded));
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    vars[QStringLiteral("CategoryPicker")] = categoryPicker(isAdmin);
    vars[QStringLiteral("AddLinkPackageHidden")] =
        m_hosterBackend && m_hosterBackend->available() ? QString() : QStringLiteral("hidden");
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("ADDLINK")), vars);
}

QString WebServer::categoryPicker(bool isAdmin) const
{
    // index 0 = none (auto-categorisation still runs)
    QString options = QStringLiteral("<option value=\"0\">%1</option>").arg(htmlText(tr("No category")));
    if (m_preferences) {
        const QList<DownloadCategory> cats = m_preferences->categories();
        for (qsizetype i = 1; i < cats.size(); ++i)
            options += QStringLiteral("<option value=\"%1\">%2</option>")
                           .arg(argStr(i), argStr(htmlText(cats.at(i).displayName())));
    }
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("CATEGORY_PICKER")),
                                         {{QStringLiteral("CategoryOptions"), options},
                                          {QStringLiteral("FormOff"), isAdmin ? QString() : QStringLiteral("disabled")}});
}

int WebServer::pickedCategory(const QUrlQuery& form, QString& notCreated)
{
    const int picked = form.queryItemValue(QStringLiteral("cat")).toInt();
    if (picked != -1)
        return picked > 0 && m_preferences && picked < m_preferences->categoryCount() ? picked : 0;
    const QString name = form.queryItemValue(QStringLiteral("newcat"), QUrl::FullyDecoded).simplified().left(100);
    if (name.isEmpty())
        return 0;
    // an existing one of that name is reused
    if (const int index = qbitCategoryIndex(name, true, Qt::CaseInsensitive); index > 0)
        return index;
    notCreated = name;
    return 0;
}

void WebServer::webAddAction(const QUrlQuery& form, const QList<WebUpload>& uploads)
{
    const bool paused = form.queryItemValue(QStringLiteral("paused")) == u"1";
    int added = 0;
    int pending = 0;
    QStringList errors;
    const auto refuse = [&errors](const QString& what, const QString& why) {
        errors << tr("%1: %2").arg(what.left(80), why);
    };

    // #93: category (eD2K, ed3k, Usenet, collections) and hoster package; absent = none,
    // so a paste or drop onto a page adds as before
    int category = 0;
    if (!formLinks(form).isEmpty() || !uploads.isEmpty()) {
        QString notCreated;
        category = pickedCategory(form, notCreated);
        if (!notCreated.isEmpty())
            refuse(notCreated, tr("category not created"));
    }
    const QString package = form.queryItemValue(QStringLiteral("package"), QUrl::FullyDecoded)
                                .simplified().left(200);

    for (const QString& link : formLinks(form)) {
        const QString lower = link.left(10).toLower();
        if (lower.startsWith(u"ed2k://")) {
            if (m_downloadQueue && m_downloadQueue->addDownloadFromED2KLink(link, {}, uint32(category), paused))
                ++added;
            else
                refuse(link, tr("not added"));
        } else if (lower.startsWith(u"ed3k:")) {   // "ed3k:file?b3=…", no slashes
            if (!m_ed3kBackend || !m_ed3kBackend->available()) {
                refuse(link, tr("ed3k is off."));
                continue;
            }
            const Ed3kWebBackend::AddResult r = m_ed3kBackend->addLink(link, category, paused);
            if (r.root.isEmpty())
                refuse(link, r.error.isEmpty() ? tr("not added") : r.error);
            else
                ++added;
        } else if (lower.startsWith(u"magnet:")) {
            if (!m_torrentBackend || !m_torrentBackend->running()) {
                refuse(link, tr("BitTorrent is off."));
                continue;
            }
            const TorrentWebAddResult r = m_torrentBackend->addMagnet(link, {}, paused, 0);
            if (r.outcome == TorrentWebAddOutcome::Added)
                ++added;
            else
                refuse(link, r.message.isEmpty() ? tr("not added") : r.message);
        } else if (lower.startsWith(u"http://") || lower.startsWith(u"https://")) {
            // an NZB link is Usenet's, any other web link the hoster's
            if (QUrl(link).path().endsWith(QStringLiteral(".nzb"), Qt::CaseInsensitive) && usenetAvailable()) {
                UsenetWebAddOptions options;
                options.paused = paused;
                options.category = m_usenetBackend->categoryExists(category) ? category : 0;
                ++pending;
                // answers later: write to the session that asked, not the current one
                m_usenetBackend->addNzbUrl(link, options,
                    [self = QPointer<WebServer>(this), link, session = m_noticeSession](const UsenetWebAddResult& r) {
                        if (r.ok() || !self)
                            return;
                        const auto n = self->m_notices.find(session);
                        if (n == self->m_notices.end())
                            return;   // its session ended
                        n->second.uiFailed = true;
                        n->second.ui = tr("%1: %2").arg(link.left(80), r.error);
                    });
            } else if (m_hosterBackend && m_hosterBackend->available()) {
                const int n = m_hosterBackend->addLinks(link, package, 0);
                if (n > 0)
                    added += n;
                else
                    refuse(link, tr("not added"));
            } else {
                refuse(link, tr("Hoster downloads are off."));
            }
        } else {
            refuse(link, tr("not a link eMule knows"));
        }
    }

    QList<WebUpload> containers;
    for (const WebUpload& file : uploads) {
        const QString ext = file.fileName.section(u'.', -1).toLower();
        if (ext == u"torrent") {
            if (!m_torrentBackend || !m_torrentBackend->running()) {
                refuse(file.fileName, tr("BitTorrent is off."));
                continue;
            }
            const TorrentWebAddResult r = m_torrentBackend->addTorrentFile(file.data, {}, paused, 0);
            if (r.outcome == TorrentWebAddOutcome::Added)
                ++added;
            else
                refuse(file.fileName, r.message.isEmpty() ? tr("not added") : r.message);
        } else if (ext == u"nzb") {
            if (!usenetAvailable()) {
                refuse(file.fileName, tr("Usenet engine unavailable"));
                continue;
            }
            UsenetWebAddOptions options;
            options.paused = paused;
            options.category = m_usenetBackend->categoryExists(category) ? category : 0;
            const UsenetWebAddResult r = m_usenetBackend->addNzb(file.data, file.fileName, options);
            if (r.ok())
                ++added;
            else
                refuse(file.fileName, r.error.isEmpty() ? tr("not added") : r.error);
        } else if (ext == u"dlc" || ext == u"rsdf" || ext == u"ccf") {
            if (!m_hosterBackend || !m_hosterBackend->available())
                refuse(file.fileName, tr("Hoster downloads are off."));
            else
                containers.append(file);
        } else if (ext == u"emulecollection") {
            // Collection reads files only
            QTemporaryFile tmp(QDir::tempPath() + QStringLiteral("/webdrop-XXXXXX.emulecollection"));
            Collection collection;
            if (!tmp.open() || tmp.write(file.data) != file.data.size() || !tmp.flush()
                || !collection.initFromFile(tmp.fileName(), file.fileName)) {
                refuse(file.fileName, tr("not a collection"));
                continue;
            }
            for (const auto& [key, entry] : collection.files()) {
                const ops::AddOutcome r = ops::addDownloadFromSearch(
                    md4str(entry->fileHash()), entry->fileName(), static_cast<uint64>(entry->fileSize()), {},
                    category, 0, paused);
                if (r.status.ok())
                    ++added;
                else
                    refuse(entry->fileName(), r.status.message);
            }
        } else {
            refuse(file.fileName, tr("not a file eMule can add"));
        }
    }
    if (!containers.isEmpty())
        openWebContainers(containers);

    if (added == 0 && pending == 0 && errors.isEmpty() && containers.isEmpty())
        return;
    notices().uiFailed = added == 0 && pending == 0 && containers.isEmpty();
    notices().ui = tr("%n download(s) added", nullptr, added);
    if (pending > 0)
        notices().ui += QStringLiteral(" — ") + tr("%n NZB link(s) being fetched", nullptr, pending);
    if (!containers.isEmpty())
        notices().ui += QStringLiteral(" — ") + tr("%n container(s) opened on the Hoster page", nullptr,
                                                    int(containers.size()));
    if (!errors.isEmpty())
        notices().ui += QStringLiteral(" — ") + errors.join(QStringLiteral("; "));
}

// ---------------------------------------------------------------------------
// ed3k page
// ---------------------------------------------------------------------------

QString WebServer::buildEd3kPage()
{
    if (!m_ed3kBackend || !m_ed3kBackend->available())
        return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("ED3K_UNAVAILABLE")));

    const QCborMap st = m_ed3kBackend->status();
    QHash<QString, QString> vars;
    const bool running = st.value(L("running")).toBool();
    vars[QStringLiteral("Ed3kState")] = htmlText(running ? tr("Running") : tr("Not running"));
    vars[QStringLiteral("Ed3kNodeId")] = htmlText(st.value(L("nodeId")).toString());
    vars[QStringLiteral("Ed3kContacts")] = QString::number(st.value(L("contacts")).toInteger());
    vars[QStringLiteral("Ed3kUsers")] = QString::number(st.value(L("users")).toInteger());
    vars[QStringLiteral("Ed3kReach")] = htmlText(!running ? QString()
                                                 : st.value(L("router")).toBool() ? tr("Router (reachable)")
                                                                                  : tr("Leaf (through a relay)"));
    QStringList endpoints;
    for (const char* key : {"endpoint4", "endpoint6"})
        if (const QString e = st.value(QLatin1String(key)).toString(); !e.isEmpty())
            endpoints << e;
    vars[QStringLiteral("Ed3kEndpoints")] = htmlText(endpoints.join(QStringLiteral(", ")));
    vars[QStringLiteral("Ed3kRates")] = htmlText(tr("Down: %1, up: %2").arg(
        formatByteRate(double(st.value(L("rateDown")).toInteger())),
        formatByteRate(double(st.value(L("rateUp")).toInteger()))));
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("ED3K")), vars);
}

QString WebServer::ed3kTransferLines(bool isAdmin, qsizetype& count) const
{
    if (!m_ed3kBackend || !m_ed3kBackend->available())
        return {};
    static const QHash<QString, QString> icons{
        {QStringLiteral("downloading"), QStringLiteral("t_downloading")}, {QStringLiteral("paused"), QStringLiteral("t_paused")},
        {QStringLiteral("hashing"), QStringLiteral("t_waitinghash")}, {QStringLiteral("complete"), QStringLiteral("t_complete")},
        {QStringLiteral("error"), QStringLiteral("t_error")}};
    const QString lineTmpl = m_templateEngine->section(QStringLiteral("TRANSFER_DOWN_LINE"));
    const QList<DownloadCategory> categories = m_preferences ? m_preferences->categories() : QList<DownloadCategory>{};
    QString lines;
    for (const QCborValue& value : m_ed3kBackend->downloads()) {
        const QCborMap r = value.toMap();
        const QString root = r.value(L("root")).toString();
        // a single-transfer join of another network has no 64-hex root
        if (!isEd3kRoot(root))
            continue;
        ++count;
        const QString name = r.value(L("name")).toString();
        const qint64 size = r.value(L("size")).toInteger();
        const qint64 done = r.value(L("done")).toInteger();
        const qint64 rate = r.value(L("rate")).toInteger();
        const int state = int(r.value(L("state")).toInteger());
        const int priority = int(r.value(L("priority")).toInteger());
        const qint64 cat = r.value(L("category")).toInteger();
        const QString gone = r.value(L("missing")).toString();   // its disk unplugged
        const QString key = gone.isEmpty() ? ed3kStateKey(state) : QStringLiteral("error");
        const QString status = gone.isEmpty() ? ed3kStateText(state) : tr("Files missing: %1 is not available").arg(gone);
        const QString error = state == 4 && gone.isEmpty() ? r.value(L("error")).toString() : QString();
        const qint64 eta = state == 3 || size <= 0 || !gone.isEmpty() ? -1 : etaSeconds(size - done, rate);
        lines += WebTemplateEngine::substitute(lineTmpl, QHash<QString, QString>{
            {QStringLiteral("DownloadFileName"), htmlText(name)},
            {QStringLiteral("DownloadFileType"), fileTypeToken(name)},
            {QStringLiteral("DownloadFileHash"), root},
            {QStringLiteral("DownloadNetwork"), QStringLiteral("ed3k")},
            // ratings and the fake check are the eD2K part file's
            {QStringLiteral("DownloadCommentIcon"), QStringLiteral("none")},
            {QStringLiteral("DownloadRating"), QStringLiteral("none")},
            {QStringLiteral("DownloadRatingTitle"), QString()},
            {QStringLiteral("DownloadFake"), QStringLiteral("none")},
            {QStringLiteral("DownloadFakeTitle"), QString()},
            {QStringLiteral("DownloadConfidence"), QString()},
            {QStringLiteral("DownloadConfidenceKey"), QStringLiteral("none")},
            {QStringLiteral("DownloadConfidenceTitle"), QString()},
            {QStringLiteral("DownloadFileSize"), size > 0 ? formatByteSize(size) : QString()},
            {QStringLiteral("DownloadSizeV"), QString::number(size)},
            {QStringLiteral("DownloadCompleted"), formatByteSize(done)},
            {QStringLiteral("DownloadCompletedV"), QString::number(done)},
            {QStringLiteral("DownloadPercent"), pctText(gone.isEmpty() ? done : 0, size)},
            {QStringLiteral("DownloadSpeed"), formatByteRate(double(rate))},
            {QStringLiteral("DownloadSpeedV"), QString::number(rate)},
            {QStringLiteral("DownloadRemaining"),
             state == 3 || size <= 0 || !gone.isEmpty() ? QString() : formatRemaining(eta, size - done)},
            {QStringLiteral("DownloadRemainingV"), QString::number(eta)},
            {QStringLiteral("DownloadSources"), QStringLiteral("%1 (%2)").arg(
                argStr(r.value(L("transferring")).toInteger()), argStr(r.value(L("sources")).toInteger()))},
            {QStringLiteral("DownloadPriority"), htmlText(ed3kPriorityText(priority))},
            // very low (4) sorts below low (0)
            {QStringLiteral("DownloadPriorityV"), QString::number(priority == 4 ? -1 : priority)},
            {QStringLiteral("DownloadStatus"), icons.value(key, QStringLiteral("t_waiting"))},
            {QStringLiteral("DownloadStatusKey"), key},
            {QStringLiteral("DownloadStatusText"), htmlText(gone.isEmpty() ? downloadStatusText(key) : tr("Files missing"))},
            {QStringLiteral("DownloadStatusTitle"), htmlText(error.isEmpty() ? status : status + QStringLiteral(": ") + error)},
            {QStringLiteral("DownloadCat"), QString::number(cat)},
            {QStringLiteral("DownloadCatText"),
             htmlText(cat > 0 && cat < categories.size() ? categories.at(cat).displayName() : tr("No category"))},
            {QStringLiteral("AdminHidden"), isAdmin ? QString() : QStringLiteral("hidden")},
        });
    }
    return lines;
}

void WebServer::webEd3kTransferAction(const QUrlQuery& form, const QString& op)
{
    if (!m_ed3kBackend || !m_ed3kBackend->available())
        return;
    using C = Ed3kWebBackend::Control;
    if (op == u"clearcompleted") {
        m_ed3kBackend->control({}, C::ClearCompleted, 0);
        return;
    }
    struct Action { C control; qint64 arg = 0; };
    static const QHash<QString, Action> actions{
        {QStringLiteral("pause"), {C::Pause}}, {QStringLiteral("stop"), {C::Pause}},   // ed3k has no Stop
        {QStringLiteral("resume"), {C::Resume}}, {QStringLiteral("cancel"), {C::Cancel}},
        {QStringLiteral("priolow"), {C::Priority, 0}}, {QStringLiteral("prionormal"), {C::Priority, 1}},
        {QStringLiteral("priohigh"), {C::Priority, 2}}};
    std::optional<Action> action;   // none: "prioauto", which ed3k does not have
    if (const auto it = actions.constFind(op); it != actions.cend())
        action = *it;
    if (op == u"category") {
        bool ok = false;
        const int cat = form.queryItemValue(QStringLiteral("cat")).toInt(&ok);
        if (ok && m_preferences && cat >= 0 && cat < m_preferences->categoryCount())
            action = Action{C::Category, cat};
    }
    int asked = 0;
    int done = 0;
    for (const QString& root : form.allQueryItemValues(QStringLiteral("file"))) {
        if (!isEd3kRoot(root))
            continue;
        ++asked;
        done += action && m_ed3kBackend->control(root, action->control, action->arg) ? 1 : 0;
    }
    if (done < asked) {
        notices().uiFailed = true;
        notices().ui = tr("%1 of %2 download(s) did not take it.").arg(argStr(asked - done), argStr(asked));
    }
}

// ---------------------------------------------------------------------------
// Messages page
// ---------------------------------------------------------------------------

QString WebServer::buildMessagesPage(bool isAdmin, const QUrlQuery& query)
{
    const QString peer = query.queryItemValue(QStringLiteral("peer")).toUpper();
    static const QRegularExpression hashRe(QStringLiteral("^[0-9A-F]{32}$"));
    const bool hasPeer = hashRe.match(peer).hasMatch();

    // Conversations: every friend, then whoever else wrote or was written to
    struct Peer {
        QString hash;
        QString name;
        bool isFriend = false;
        bool online = false;
        QString lastSeen;
        int lines = 0;
    };
    QList<Peer> peers;
    const auto findPeer = [&peers](const QString& hash) -> Peer* {
        for (Peer& p : peers)
            if (p.hash == hash)
                return &p;
        return nullptr;
    };
    if (m_friendList) {
        for (const auto& f : m_friendList->friends()) {
            Peer p;
            p.isFriend = true;
            p.hash = f->hasUserhash() ? md4str(f->userHash().data()).toUpper() : QString();
            p.name = f->name().isEmpty() ? f->lastUsedAddress().toString() : f->name();
            const UpDownClient* c = f->linkedClient();
            p.online = c && c->socket() && c->socket()->isConnected();
            p.lastSeen = f->lastSeen() > 0
                ? QDateTime::fromSecsSinceEpoch(f->lastSeen()).toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                : QString();
            peers.append(p);
        }
    }
    for (const WebChatLine& line : m_chatLog) {
        if (line.userHash.isEmpty())
            continue;
        if (Peer* p = findPeer(line.userHash)) {
            ++p->lines;
            if (p->name.isEmpty())
                p->name = line.name;
            continue;
        }
        Peer p;
        p.hash = line.userHash;
        p.name = line.name;
        p.lines = 1;
        if (theApp.clientList) {
            std::array<uint8, 16> h{};
            if (decodeBase16(line.userHash, h.data(), 16) == 16)
                if (const auto* c = theApp.clientList->findByUserHash(h.data(), 0, 0))
                    p.online = c->socket() && c->socket()->isConnected();
        }
        peers.append(p);
    }

    const QString friendTmpl = m_templateEngine->section(QStringLiteral("FRIEND_LINE"));
    QString friendLines;
    QString peerName;
    for (const Peer& p : std::as_const(peers)) {
        QHash<QString, QString> v;
        v[QStringLiteral("FriendHash")] = p.hash;
        v[QStringLiteral("FriendName")] = htmlText(p.name.isEmpty() ? p.hash : p.name);
        v[QStringLiteral("FriendIcon")] = p.isFriend ? QStringLiteral("l_friend") : QStringLiteral("l_users");
        v[QStringLiteral("FriendStatusKey")] = p.online ? QStringLiteral("online") : QStringLiteral("offline");
        v[QStringLiteral("FriendStatus")] = htmlText(p.online ? tr("Connected") : tr("Offline"));
        v[QStringLiteral("FriendLastSeen")] = htmlText(p.lastSeen);
        v[QStringLiteral("FriendLines")] = p.lines > 0 ? QString::number(p.lines) : QString();
        v[QStringLiteral("FriendActive")] = hasPeer && p.hash == peer ? QStringLiteral("active") : QString();
        if (hasPeer && p.hash == peer)
            peerName = p.name;
        friendLines += WebTemplateEngine::substitute(friendTmpl, v);
    }

    const QString chatTmpl = m_templateEngine->section(QStringLiteral("CHAT_LINE"));
    QString chatLines;
    if (hasPeer) {
        for (const WebChatLine& line : m_chatLog) {
            if (line.userHash != peer)
                continue;
            QHash<QString, QString> v;
            v[QStringLiteral("ChatDir")] = line.incoming ? QStringLiteral("in") : QStringLiteral("out");
            v[QStringLiteral("ChatTime")] = line.when.toString(QStringLiteral("HH:mm:ss"));
            v[QStringLiteral("ChatName")] = htmlText(line.incoming ? (line.name.isEmpty() ? peerName : line.name)
                                                                   : (m_preferences ? m_preferences->nick() : tr("Me")));
            v[QStringLiteral("ChatText")] = line.imagePng.isEmpty() ? htmlText(line.text)
                : QStringLiteral("<img alt=\"captcha\" src=\"data:image/png;base64,%1\"> %2").arg(
                      QString::fromLatin1(line.imagePng.toBase64()),
                      htmlText(tr("Type what the picture shows and send it, or your message is not delivered.")));
            chatLines += WebTemplateEngine::substitute(chatTmpl, v);
        }
    }

    QHash<QString, QString> vars;
    vars[QStringLiteral("FriendLines")] = friendLines;
    vars[QStringLiteral("FriendCount")] = QString::number(m_friendList ? m_friendList->count() : 0);
    vars[QStringLiteral("ChatLines")] = chatLines;
    vars[QStringLiteral("ChatPeer")] = hasPeer ? peer : QString();
    vars[QStringLiteral("ChatTitle")] = htmlText(hasPeer ? (peerName.isEmpty() ? peer : peerName)
                                                         : tr("Pick a friend to chat with."));
    vars[QStringLiteral("ChatHidden")] = hasPeer ? QString() : QStringLiteral("hidden");
    vars[QStringLiteral("ChatIsFriend")] =
        hasPeer && m_friendList && m_friendList->isAlreadyFriend(peer) ? QStringLiteral("1") : QStringLiteral("0");
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("MESSAGES")), vars);
}

void WebServer::webMessagesAction(const QUrlQuery& form)
{
    const QString op = form.queryItemValue(QStringLiteral("op"));
    const QString peer = form.queryItemValue(QStringLiteral("peer")).toUpper();
    if (op == u"send") {
        const QString text = form.queryItemValue(QStringLiteral("text"), QUrl::FullyDecoded).trimmed();
        if (text.isEmpty())
            return;
        // eMule's chat window caps a line; a longer one is cut by the client anyway
        const QString message = text.left(450);
        const ops::Status st = ops::sendChatMessage(peer, message);
        if (!st.ok()) {
            notices().uiFailed = true;
            notices().ui = tr("Not sent: %1").arg(st.message);
            return;
        }
        QString name;
        std::array<uint8, 16> h{};
        if (theApp.clientList && decodeBase16(peer, h.data(), 16) == 16)
            if (const auto* c = theApp.clientList->findByUserHash(h.data(), 0, 0))
                name = c->userName();
        noteChatMessage(peer, name, message, /*incoming*/ false);
        return;
    }
    if (!m_friendList)
        return;
    if (op == u"addfriend") {
        const QString hashStr = form.queryItemValue(QStringLiteral("hash")).trimmed();
        const Address addr = Address::fromString(form.queryItemValue(QStringLiteral("addr"), QUrl::FullyDecoded).trimmed());
        const uint16 port = form.queryItemValue(QStringLiteral("port")).toUShort();
        std::array<uint8, 16> hash{};
        const bool hasHash = hashStr.size() == 32 && decodeBase16(hashStr, hash.data(), 16) == 16;
        Friend* f = (hasHash || (!addr.isNull() && port > 0))
            ? m_friendList->addFriend(hasHash ? hash.data() : nullptr, addr, port,
                                      form.queryItemValue(QStringLiteral("name"), QUrl::FullyDecoded).trimmed().left(255),
                                      hasHash)
            : nullptr;
        if (!f) {
            notices().uiFailed = true;
            notices().ui = tr("Failed to add friend: give a user hash, or an address and port.");
            return;
        }
        saveFriends();
        notices().uiFailed = false;
        notices().ui = tr("Friend added.");
        return;
    }
    if (op == u"removefriend") {
        std::array<uint8, 16> hash{};
        if (peer.size() != 32 || decodeBase16(peer, hash.data(), 16) != 16)
            return;
        if (Friend* f = m_friendList->searchFriend(hash.data())) {
            m_friendList->removeFriend(f);
            saveFriends();
        }
        return;
    }
    if (op == u"clearchat") {
        std::erase_if(m_chatLog, [&peer](const WebChatLine& l) { return l.userHash == peer; });
        return;
    }
}

// ---------------------------------------------------------------------------
// Scheduler page
// ---------------------------------------------------------------------------

QString WebServer::buildSchedulerPage(bool isAdmin)
{
    const QString lineTmpl = m_templateEngine->section(QStringLiteral("SCHEDULE_LINE"));
    QString lines;
    const int n = theApp.scheduler ? theApp.scheduler->count() : 0;
    for (int i = 0; i < n; ++i) {
        const ScheduleEntry* e = theApp.scheduler->schedule(i);
        if (!e)
            continue;
        QStringList actions;
        for (size_t a = 0; a < e->actions.size() && e->actions[a] != ScheduleAction::None; ++a) {
            const SchedActionInfo* info = schedAction(static_cast<int>(e->actions[a]));
            QString text = info ? tr(info->name) : QString::number(static_cast<int>(e->actions[a]));
            if (info && info->value != SchedValue::None)
                text += QStringLiteral(": ") + e->values[a]
                        + (info->value == SchedValue::Rate ? QStringLiteral(" ") + tr("KB/s") : QString());
            actions << text;
        }
        QHash<QString, QString> v;
        v[QStringLiteral("ScheduleIndex")] = QString::number(i);
        v[QStringLiteral("ScheduleTitle")] = htmlText(e->title);
        v[QStringLiteral("ScheduleDay")] = htmlText(schedDayText(static_cast<int>(e->day)));
        v[QStringLiteral("ScheduleTime")] = e->endTime == 0
            ? htmlText(tr("from %1").arg(hhmm(e->startTime)))
            : htmlText(QStringLiteral("%1 – %2").arg(hhmm(e->startTime), hhmm(e->endTime)));
        v[QStringLiteral("ScheduleActions")] = htmlText(actions.join(QStringLiteral(", ")));
        v[QStringLiteral("ScheduleEnabled")] = e->enabled ? QStringLiteral("checked") : QString();
        v[QStringLiteral("ScheduleStatusKey")] = e->enabled ? QStringLiteral("enabled") : QStringLiteral("disabled");
        v[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
        lines += WebTemplateEngine::substitute(lineTmpl, v);
    }

    QString dayOptions;
    for (int d = 0; d <= 10; ++d)
        dayOptions += QStringLiteral("<option value=\"%1\">%2</option>").arg(QString::number(d), htmlText(schedDayText(d)));
    QString actionOptions;
    for (const SchedActionInfo& info : kSchedActions)
        actionOptions += QStringLiteral("<option value=\"%1\" data-value=\"%2\">%3</option>")
                             .arg(QString::number(info.id),
                                  info.value == SchedValue::None ? QStringLiteral("0") : QStringLiteral("1"),
                                  htmlText(tr(info.name)));

    QHash<QString, QString> vars;
    vars[QStringLiteral("ScheduleLines")] = lines;
    vars[QStringLiteral("SchedulerChecked")] =
        m_preferences && m_preferences->schedulerEnabled() ? QStringLiteral("checked") : QString();
    vars[QStringLiteral("ScheduleDayOptions")] = dayOptions;
    vars[QStringLiteral("ScheduleActionOptions")] = actionOptions;
    vars[QStringLiteral("ScheduleCount")] = QString::number(n);
    vars[QStringLiteral("FormOff")] = isAdmin ? QString() : QStringLiteral("disabled");
    return WebTemplateEngine::substitute(m_templateEngine->section(QStringLiteral("SCHEDULER")), vars);
}

void WebServer::webSchedulerAction(const QUrlQuery& form)
{
    if (!theApp.scheduler || !m_preferences)
        return;
    Preferences& prefs = *m_preferences;
    const QString op = form.queryItemValue(QStringLiteral("op"));
    bool okIndex = false;
    const int index = form.queryItemValue(QStringLiteral("i")).toInt(&okIndex);
    const bool validIndex = okIndex && index >= 0 && index < theApp.scheduler->count();

    if (op == u"enable") {
        const bool on = form.queryItemValue(QStringLiteral("on")) == u"1";
        prefs.setSchedulerEnabled(on);
        if (on)
            theApp.scheduler->check(true);
        else
            theApp.scheduler->stop();
        prefs.saveInBackground();
        return;
    }
    if (op == u"toggle" && validIndex) {
        changeSchedules(prefs, [index](Scheduler& s) {
            if (ScheduleEntry* e = s.schedule(index))
                e->enabled = !e->enabled;
        });
        return;
    }
    if (op == u"remove" && validIndex) {
        changeSchedules(prefs, [index](Scheduler& s) { s.removeSchedule(index); });
        return;
    }
    if (op == u"add") {
        const QTime start = QTime::fromString(form.queryItemValue(QStringLiteral("start"), QUrl::FullyDecoded), QStringLiteral("HH:mm"));
        const QString endText = form.queryItemValue(QStringLiteral("end"), QUrl::FullyDecoded);
        const QTime end = QTime::fromString(endText, QStringLiteral("HH:mm"));
        const int day = form.queryItemValue(QStringLiteral("day")).toInt();
        const int actionId = form.queryItemValue(QStringLiteral("action")).toInt();
        const QString value = form.queryItemValue(QStringLiteral("value"), QUrl::FullyDecoded).trimmed();
        const SchedActionInfo* info = schedAction(actionId);
        bool valueOk = true;
        if (info && info->value != SchedValue::None) {
            const int n = value.toInt(&valueOk);
            valueOk = valueOk && (n >= 0 || info->value == SchedValue::Category);
        }
        if (!start.isValid() || (!endText.isEmpty() && !end.isValid()) || day < 0 || day > 10 || !info
            || !isKnownScheduleAction(actionId) || !valueOk) {
            notices().uiFailed = true;
            notices().ui = tr("Nothing was saved: a value is missing or out of range.");
            return;
        }
        auto entry = std::make_unique<ScheduleEntry>();
        entry->title = form.queryItemValue(QStringLiteral("title"), QUrl::FullyDecoded).trimmed().left(100);
        if (entry->title.isEmpty())
            entry->title = tr("New Schedule");
        // only the time of day counts (Scheduler::check)
        entry->startTime = QDateTime(QDate::currentDate(), start).toSecsSinceEpoch();
        entry->endTime = endText.isEmpty() ? 0 : QDateTime(QDate::currentDate(), end).toSecsSinceEpoch();
        entry->day = static_cast<ScheduleDay>(day);
        entry->actions[0] = static_cast<ScheduleAction>(actionId);
        entry->values[0] = info->value == SchedValue::None ? QString() : value;
        entry->enabled = true;
        changeSchedules(prefs, [&entry](Scheduler& s) { s.addSchedule(std::move(entry)); });
        notices().uiFailed = false;
        notices().ui = tr("Schedule added.");
        return;
    }
}

} // namespace eMule
