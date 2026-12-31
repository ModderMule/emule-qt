/// @file tst_WebServer.cpp
/// @brief Unit tests for the JSON REST API WebServer (Module 19).

#include "net/BindAddress.h"
#include "net/ListenConflict.h"
#include "TestHelpers.h"
#include "webserver/ApiBackend.h"
#include "webserver/ApiEventHub.h"
#include "webserver/JsonSerializers.h"
#include "webserver/OpenApiWriter.h"
#include "webserver/WebServer.h"
#include "app/AppContext.h"
#include "prefs/PreferenceSchema.h"
#include "webserver/StreamTokenStore.h"
#include "webserver/WebSessionManager.h"
#include "webserver/WebTemplateEngine.h"
#include "webserver/WebTemplateStrings.h"
#include "utils/OtherFunctions.h"
#include "enodemeta/MetaHash.h"
#include "utils/StringUtils.h"

#include "app/AppConfig.h"
#include "app/TranslationRouter.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/FolderMounts.h"
#include "utils/PathUtils.h"
#include "friends/FriendList.h"
#include "prefs/Preferences.h"
#include "search/SearchFile.h"
#include "search/SearchStarter.h"
#include "search/SearchList.h"
#include "protocol/Tag.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/SaveFolderSpace.h"
#include "stats/Statistics.h"
#include "stats/StatsHistory.h"
#include "transfer/DownloadQueue.h"
#include "transfer/Scheduler.h"
#include "transfer/UploadQueue.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"

#include <QMessageAuthenticationCode>
#include <QCborArray>
#include <QCborMap>
#include <QHash>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkCookieJar>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QProcess>
#include <QSslError>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTranslator>

#include <algorithm>
#include <cstring>
#include <functional>
#include <QTimer>

using namespace eMule;

namespace {

/// A whole `<--TMPL_NAME-->` section of @p text, markers included; empty when absent.
QString templateSection(const QString& text, const QString& name)
{
    const QString open = QStringLiteral("<--TMPL_%1-->").arg(name);
    const QString close = QStringLiteral("<--TMPL_%1_END-->").arg(name);
    const qsizetype from = text.indexOf(open);
    const qsizetype to = text.indexOf(close, from);
    return (from < 0 || to < 0) ? QString{} : text.mid(from, to - from);
}

QString sha256Hex(const QString& text)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
}

/// The stream token the Usenet page script was given; empty when none.
QString pageStreamToken(const QString& page)
{
    static const QRegularExpression rx(QStringLiteral("var UN=\\{token:'([0-9a-f]*)'"));
    const QRegularExpressionMatch m = rx.match(page);
    return m.hasMatch() ? m.captured(1) : QString();
}

QCborMap usenetFileRow(int index, const QString& name, bool par2 = false)
{
    return QCborMap{
        {QStringLiteral("index"), index},
        {QStringLiteral("name"), name},
        {QStringLiteral("size"), qint64(1000000)},
        {QStringLiteral("percent"), 25},
        {QStringLiteral("finalPath"), QString()},
        {QStringLiteral("isPar2"), par2},
        {QStringLiteral("missingSegments"), 0},
        {QStringLiteral("previewable"), !par2},
        {QStringLiteral("previewNote"), QString()},
    };
}

/// Two releases in the GetUsenetQueue shape: one downloading in category 1 whose
/// name is hostile to both HTML and the template engine, one finished in category 2.
QCborArray fakeUsenetRows()
{
    const QCborMap a{
        {QStringLiteral("id"), QStringLiteral("item-a")},
        {QStringLiteral("name"), QStringLiteral("<b>[Session]</b> Movie")},
        {QStringLiteral("status"), 1},
        {QStringLiteral("statusText"), QStringLiteral("Downloading")},
        {QStringLiteral("priority"), 0},
        {QStringLiteral("category"), 1},
        {QStringLiteral("percent"), 25},
        {QStringLiteral("totalBytes"), qint64(2000000)},
        {QStringLiteral("decodedBytes"), qint64(500000)},
        {QStringLiteral("progressBytes"), qint64(500000)},
        {QStringLiteral("healthPercent"), -1},
        {QStringLiteral("files"), QCborArray{usenetFileRow(0, QStringLiteral("Movie.mkv")),
                                             usenetFileRow(1, QStringLiteral("Movie.par2"), true)}},
        {QStringLiteral("publishedFiles"), QCborArray{}},
    };
    const QCborMap b{
        {QStringLiteral("id"), QStringLiteral("item-b")},
        {QStringLiteral("name"), QStringLiteral("Other Release")},
        {QStringLiteral("status"), 3},
        {QStringLiteral("statusText"), QStringLiteral("Completed")},
        {QStringLiteral("priority"), 1},
        {QStringLiteral("category"), 2},
        {QStringLiteral("percent"), 100},
        {QStringLiteral("totalBytes"), qint64(1000000)},
        {QStringLiteral("decodedBytes"), qint64(1000000)},
        {QStringLiteral("progressBytes"), qint64(1000000)},
        {QStringLiteral("healthPercent"), 100},
        {QStringLiteral("healthProbed"), true},
        {QStringLiteral("files"), QCborArray{usenetFileRow(0, QStringLiteral("Other.mkv"))}},
        {QStringLiteral("publishedFiles"), QCborArray{QCborMap{
            {QStringLiteral("name"), QStringLiteral("Other.mkv")},
            {QStringLiteral("path"), QStringLiteral("/in/Other.mkv")},
            {QStringLiteral("relPath"), QStringLiteral("Other.mkv")},
            {QStringLiteral("size"), qint64(100)},
        }}},
    };
    return QCborArray{a, b};
}

/// The daemon half of the REST API, in memory. Preferences land in the test's
/// own object through the same keys the daemon's setter chain knows.
class FakeApiBackend final : public ApiBackend {
public:
    Preferences* prefs = nullptr;
    QList<LogRecord> records;
    QJsonArray categoryRows{QJsonObject{{QStringLiteral("index"), 0},
                                        {QStringLiteral("title"), QString()}}};
    QStringList calls;
    bool shutdownRequested = false;
    bool restartRequested = false;

    [[nodiscard]] QList<LogRecord> logs(qint64 sinceId) const override
    {
        QList<LogRecord> out;
        for (const LogRecord& r : records) {
            if (r.id > sinceId)
                out.append(r);
        }
        return out;
    }

    [[nodiscard]] QJsonArray categories() const override { return categoryRows; }

    ops::Status setCategories(const QJsonArray& list) override
    {
        QJsonArray stored;
        for (qsizetype i = 0; i < list.size(); ++i) {
            QJsonObject row = list.at(i).toObject();
            if (i > 0 && row.value(QStringLiteral("title")).toString().isEmpty())
                return ops::Status::fail(400, QStringLiteral("A category needs a title"));
            calls.append(QStringLiteral("cat:%1<-%2").arg(i).arg(
                row.value(QStringLiteral("oldIndex")).toInt(-1)));
            row.remove(QStringLiteral("oldIndex"));
            row.insert(QStringLiteral("index"), i);
            stored.append(row);
        }
        categoryRows = stored;
        return {};
    }

    PrefApplyReport nextPrefReport;

    PrefApplyReport applyPreferences(const PrefChanges& changes) override
    {
        for (const auto& [key, value] : changes) {
            calls.append(QStringLiteral("pref:%1").arg(key));
            if (!prefs)
                continue;
            if (key == QLatin1StringView("nick"))
                prefs->setNick(value.toString());
            else if (key == QLatin1StringView("maxUpload"))
                prefs->setMaxUpload(static_cast<uint32>(value.toInteger()));
            else if (key == QLatin1StringView("maxDownload"))
                prefs->setMaxDownload(static_cast<uint32>(value.toInteger()));
            else if (key == QLatin1StringView("autoConnect"))
                prefs->setAutoConnect(value.toBool());
            else if (key == QLatin1StringView("port"))
                prefs->setPort(static_cast<uint16>(value.toInteger()));
            else if (key == QLatin1StringView("udpPort"))
                prefs->setUdpPort(static_cast<uint16>(value.toInteger()));
            else if (key == QLatin1StringView("btDefaultTrackers"))
                prefs->setBtDefaultTrackers(Preferences::rpcUrlList(value));
        }
        return nextPrefReport;
    }

    QString moveDownload(const QString& network, const QString& id, const QString& folder) override
    {
        calls.append(QStringLiteral("move:%1:%2:%3").arg(network, id, folder));
        return id == QLatin1StringView("bad") ? QStringLiteral("no such download") : QString();
    }
    QHash<QString, int> known;   ///< knownTypes() by key; else 5 (Unknown)
    [[nodiscard]] QList<int> knownTypes(const QStringList& keys) const override
    {
        QList<int> types;
        for (const QString& k : keys)
            types.append(known.value(k, 5));
        return types;
    }
    void sharedFileDeleted(const QString& path) override { calls.append(QStringLiteral("deleted:") + path); }

    void requestShutdown() override { shutdownRequested = true; }
    void requestRestart() override { restartRequested = true; }
};

#ifdef EMULE_HAVE_BITTORRENT
/// Two torrents: A downloads, B seeds. Records what the web server asked for.
class FakeTorrentBackend final : public TorrentWebBackend {
public:
    static QString idA() { return QStringLiteral("bt:v1:") + QString(40, QLatin1Char('A')); }
    static QString idB() { return QStringLiteral("bt:v1:") + QString(40, QLatin1Char('B')); }

    bool isRunning = true;
    bool actionResult = true;
    mutable QStringList calls;
    TorrentWebAddResult nextAdd;
    QByteArray lastFile;
    QString lastMagnet;
    QString lastSavePath;
    bool lastPaused = false;
    int lastCategory = -1;
    QHash<QString, int> categories;
    QCborMap optionMap{{QStringLiteral("downloadLimitKb"), 0}, {QStringLiteral("uploadLimitKb"), 0},
                     {QStringLiteral("maxPeers"), 0},        {QStringLiteral("ratioMode"), 0},
                     {QStringLiteral("ratioPercent"), 100},  {QStringLiteral("seedTimeMode"), 0},
                     {QStringLiteral("seedTimeMinutes"), 60}};
    QList<int> priorities{4, 4, 4};
    QStringList paths;   ///< of the files; empty: f0, f1, …
    QStringList trackerUrls{QStringLiteral("udp://tracker.test:6969/announce")};

    bool running() const override { return isRunning; }
    QCborMap status() const override
    {
        return {{QStringLiteral("available"), true}, {QStringLiteral("running"), isRunning},
                {QStringLiteral("torrents"), 2}};
    }
    QCborArray torrents() const override { return {torrent(idA()), torrent(idB())}; }
    QCborMap torrent(const QString& id) const override
    {
        if (id == idA())
            return {{QStringLiteral("id"), id}, {QStringLiteral("name"), QStringLiteral("Alpha")},
                    {QStringLiteral("state"), 3}, {QStringLiteral("size"), 100}, {QStringLiteral("numFiles"), 3},
                    {QStringLiteral("done"), 40}, {QStringLiteral("hasMetadata"), true},
                    {QStringLiteral("rateDown"), 500}, {QStringLiteral("rateUp"), 0},
                    {QStringLiteral("paused"), false}, {QStringLiteral("error"), QString()},
                    {QStringLiteral("pieceMap"), QByteArray(4, '\x80')},
                    {QStringLiteral("hashV1"), QString(40, QLatin1Char('a'))},
                    {QStringLiteral("savePath"), QStringLiteral("/dl")},
                    {QStringLiteral("category"), categories.value(id)}};
        if (id == idB())
            return {{QStringLiteral("id"), id}, {QStringLiteral("name"), QStringLiteral("Beta")},
                    {QStringLiteral("state"), 5}, {QStringLiteral("size"), 50}, {QStringLiteral("numFiles"), 1},
                    {QStringLiteral("done"), 50}, {QStringLiteral("hasMetadata"), true},
                    {QStringLiteral("rateDown"), 0}, {QStringLiteral("rateUp"), 0},
                    {QStringLiteral("paused"), false}, {QStringLiteral("error"), QString()},
                    {QStringLiteral("pieceMap"), QByteArray(4, '\xff')},
                    {QStringLiteral("hashV1"), QString(40, QLatin1Char('b'))},
                    {QStringLiteral("savePath"), QStringLiteral("/dl")},
                    {QStringLiteral("uploaded"), 100}, {QStringLiteral("downloaded"), 50},
                    {QStringLiteral("category"), categories.value(id)}};
        return {};
    }
    QCborMap details(const QString& id) const override
    {
        calls << QStringLiteral("details:") + id;
        if (torrent(id).isEmpty())
            return {};
        QCborArray files;
        for (qsizetype i = 0; i < priorities.size(); ++i)
            files.append(QCborMap{{QStringLiteral("index"), i},
                                  {QStringLiteral("path"), paths.value(i, QStringLiteral("f%1").arg(i))},
                                  {QStringLiteral("priority"), priorities.at(i)},
                                  {QStringLiteral("availability"), i == 0 ? 0.25 : -1.0}});
        QCborArray trackers;
        for (const QString& url : trackerUrls)
            trackers.append(QCborMap{{QStringLiteral("url"), url}, {QStringLiteral("tier"), 0}});
        return {{QStringLiteral("files"), files},
                {QStringLiteral("peers"), QCborArray{QCborMap{{QStringLiteral("address"), QStringLiteral("10.0.0.1:6881")},
                                                              {QStringLiteral("flags"), QStringLiteral("DE")}}}},
                {QStringLiteral("trackers"), trackers},
                {QStringLiteral("availabilityMap"), QByteArray(4, '\x02')},
                {QStringLiteral("options"), optionMap}};
    }
    TorrentWebAddResult addTorrentFile(const QByteArray& data, const QString& savePath, bool paused,
                                       int category) override
    {
        lastFile = data;
        lastSavePath = savePath;
        lastPaused = paused;
        lastCategory = category;
        return nextAdd;
    }
    TorrentWebAddResult addMagnet(const QString& uri, const QString& savePath, bool paused, int category) override
    {
        lastMagnet = uri;
        lastSavePath = savePath;
        lastPaused = paused;
        lastCategory = category;
        return nextAdd;
    }
    bool setCategory(const QStringList& ids, int category) override
    {
        for (const QString& id : ids)
            categories[id] = category;
        calls << QStringLiteral("category:%1:%2").arg(ids.join(u','), QString::number(category));
        return true;
    }
    QCborMap options(const QStringList& ids) const override
    {
        QCborMap out;
        for (const QString& id : ids) {
            if (!torrent(id).isEmpty())
                out.insert(id, optionMap);
        }
        return out;
    }
    bool remove(const QString& id, bool deleteFiles) override
    {
        calls << QStringLiteral("remove:%1:%2").arg(id, deleteFiles ? QStringLiteral("true") : QStringLiteral("false"));
        return actionResult;
    }
    bool pause(const QString& id) override { calls << QStringLiteral("pause:") + id; return actionResult; }
    bool resume(const QString& id) override { calls << QStringLiteral("resume:") + id; return actionResult; }
    bool recheck(const QString& id) override { calls << QStringLiteral("recheck:") + id; return actionResult; }
    bool reannounce(const QString& id) override { calls << QStringLiteral("reannounce:") + id; return actionResult; }
    bool setFilePriorities(const QString&, const QList<int>& p) override
    {
        priorities = p;
        return true;
    }
    bool setOptions(const QString&, const QCborMap& o) override
    {
        optionMap = o;
        return true;
    }
    bool addTrackers(const QString&, const QStringList& urls) override
    {
        trackerUrls += urls;
        return true;
    }
    bool removeTrackers(const QString&, const QStringList& urls) override
    {
        for (const QString& u : urls)
            trackerUrls.removeAll(u);
        return true;
    }
};
#endif

/// Two hoster items; records the actions and adds.
class FakeHosterBackend final : public HosterWebBackend {
public:
    mutable QStringList calls;
    QCborArray packaged;   ///< listed instead of the fixed items

    bool available() const override { return true; }
    QCborArray items() const override
    {
        if (!packaged.isEmpty())
            return packaged;
        return {QCborMap{{QStringLiteral("id"), 7}, {QStringLiteral("name"), QStringLiteral("<i>clip</i>.mkv")},
                         {QStringLiteral("host"), QStringLiteral("files.test")}, {QStringLiteral("size"), 200},
                         {QStringLiteral("done"), 50}, {QStringLiteral("speed"), 1000}, {QStringLiteral("state"), 5},
                         {QStringLiteral("priority"), 2}},
                QCborMap{{QStringLiteral("id"), 8}, {QStringLiteral("url"), QStringLiteral("https://files.test/x")},
                         {QStringLiteral("state"), 12}},
                // proxy download, not proven; its link carries a session
                QCborMap{{QStringLiteral("id"), 9}, {QStringLiteral("url"), QStringLiteral("https://files.test/y?session=1")},
                         {QStringLiteral("state"), 5}, {QStringLiteral("unverified"), true}, {QStringLiteral("hadProxy"), true}}};
    }
    int setCategory(const QList<quint32>& ids, int category) override
    {
        calls << QStringLiteral("category:%1:%2").arg(ids.value(0)).arg(category);
        return ids.contains(7) ? 1 : 0;
    }
    int addLinks(const QString& text, const QString& package, int category) override
    {
        calls << QStringLiteral("add:%1:%2").arg(text, package);
        if (category > 0)
            calls << QStringLiteral("addCategory:%1").arg(category);
        return int(text.count(QLatin1Char('\n'))) + 1;
    }
    bool action(quint32 id, const QString& op) override
    {
        calls << QStringLiteral("%1:%2").arg(op).arg(id);
        return id == 7;
    }
    int setPriority(const QList<quint32>& packageIds, const QList<quint32>& ids, int priority) override
    {
        const auto join = [](const QList<quint32>& l) {
            QStringList out;
            for (const quint32 id : l)
                out << QString::number(id);
            return out.join(QLatin1Char(','));
        };
        calls << QStringLiteral("priority:%1:%2:%3").arg(join(packageIds), join(ids)).arg(priority);
        return int(packageIds.size() + ids.size());
    }
    void openContainer(const QByteArray& data, const QString& fileName,
                       std::function<void(int, const QString&)> done) override
    {
        calls << QStringLiteral("container:%1:%2").arg(fileName, QString::fromLatin1(data));
        if (data == "bad")
            done(0, QStringLiteral("invalid"));
        else
            done(3, {});
    }
    QString setViaProxy(quint32 id, bool on) override
    {
        calls << QStringLiteral("proxy:%1:%2").arg(id).arg(int(on));
        return id == 8 ? QStringLiteral("downloading through proxies is off") : QString();
    }
    std::optional<QCborMap> proxyBuy(quint32 id) const override
    {
        if (id != 9)
            return std::nullopt;
        return QCborMap{{QStringLiteral("phase"), 13}, {QStringLiteral("spent"), 12'500'000}, {QStringLiteral("spentToday"), 13'000'000}, {QStringLiteral("ownChecked"), 2},
                        {QStringLiteral("proxies"), QCborArray{QCborMap{{QStringLiteral("node"), QStringLiteral("abcdef0123")},
                             {QStringLiteral("state"), QStringLiteral("turn")}, {QStringLiteral("note"), QStringLiteral("<b>")},
                             {QStringLiteral("pieces"), 3}, {QStringLiteral("sampled"), true},
                             {QStringLiteral("ownSampled"), true}}}}};
    }
    QCborMap proxyCache() const override
    {
        return QCborMap{{QStringLiteral("running"), true}, {QStringLiteral("cap"), 1000}, {QStringLiteral("used"), 200},
                        {QStringLiteral("rows"), QCborArray{QCborMap{{QStringLiteral("link"), QString(64, QLatin1Char('c'))},
                             {QStringLiteral("size"), 200}, {QStringLiteral("name"), QStringLiteral("<i>cached</i>")},
                             {QStringLiteral("have"), 1}, {QStringLiteral("total"), 1}, {QStringLiteral("whole"), true},
                             {QStringLiteral("seed"), true}}}}};
    }
    QString proxyCacheAction(CacheAction action, const QString& link, qint64 size, const QString& folder) override
    {
        calls << QStringLiteral("cache:%1:%2:%3:%4").arg(int(action)).arg(link.left(2)).arg(size).arg(folder);
        return size == 200 ? QString() : QStringLiteral("No such blob.");
    }
};

/// One ed3k download; records the calls.
class FakeEd3kBackend final : public Ed3kWebBackend {
public:
    static QString root() { return QString(64, QLatin1Char('a')); }
    mutable QStringList calls;
    bool on = true;

    bool available() const override { return on; }
    QCborArray downloads() const override
    {
        return {QCborMap{{QStringLiteral("root"), root()}, {QStringLiteral("name"), QStringLiteral("film.mkv")},
                         {QStringLiteral("size"), 1000}, {QStringLiteral("done"), 250}, {QStringLiteral("state"), 1},
                         {QStringLiteral("priority"), 2}, {QStringLiteral("blocks"), QByteArray("\x01")}},
                // single transfer mode row of another network: not listed
                QCborMap{{QStringLiteral("root"), QStringLiteral("bt:xyz")}, {QStringLiteral("name"), QStringLiteral("t")}}};
    }
    QCborArray kadContacts() const override { return {QCborMap{{QStringLiteral("id"), QStringLiteral("0a")}, {QStringLiteral("family"), 6}}}; }
    QCborArray creditPeers() const override { return {QCborMap{{QStringLiteral("address"), QStringLiteral("0x01")}}}; }
    AddResult add(const QString& hexRoot, qint64 size, const QString& name, int category, bool paused) override
    {
        calls << QStringLiteral("add:%1:%2:%3:%4:%5").arg(hexRoot).arg(size).arg(name).arg(category).arg(paused);
        return {hexRoot, {}};
    }
    int lastCategory = -1;
    AddResult addLink(const QString& link, int category, bool) override
    {
        lastCategory = category;
        calls << QStringLiteral("link:") + link;
        if (!link.startsWith(QStringLiteral("ed3k:")))
            return {{}, QStringLiteral("not an ed3k link")};
        return {root(), {}};
    }
    bool control(const QString& hexRoot, Control action, qint64 arg) override
    {
        calls << QStringLiteral("control:%1:%2:%3").arg(hexRoot).arg(int(action)).arg(arg);
        return true;
    }
    QString moveTo(const QString& hexRoot, const QString& dir) override
    {
        calls << QStringLiteral("move:%1:%2").arg(hexRoot, dir);
        return {};
    }
    QString rename(const QString& hexRoot, const QString& name) override
    {
        calls << QStringLiteral("rename:%1:%2").arg(hexRoot, name);
        return name.contains(QLatin1Char('/')) ? QStringLiteral("Invalid file name") : QString();
    }
};

class FakeIndexerBackend final : public IndexerWebBackend {
public:
    mutable QStringList calls;
    bool hasUsenet = true;

    bool available() const override { return true; }
    StartResult start(const Query& q) override
    {
        calls << QStringLiteral("start:%1:%2:%3:%4").arg(q.text).arg(q.torrents).arg(q.mode, q.indexers.join(u','));
        if (q.torrents)
            return {.error = QStringLiteral("No torrent indexer is configured."), .noIndexer = true};
        return {.id = 7};
    }
    QCborArray searches() const override { return {*search(7)}; }
    std::optional<QCborMap> search(quint32 id) const override
    {
        if (id != 7)
            return std::nullopt;
        return QCborMap{{QStringLiteral("id"), 7}, {QStringLiteral("network"), QStringLiteral("usenet")},
                        {QStringLiteral("running"), false}, {QStringLiteral("count"), 1}};
    }
    std::optional<QCborArray> results(quint32 id) const override
    {
        if (id != 7)
            return std::nullopt;
        return QCborArray{QCborMap{{QStringLiteral("id"), QStringLiteral("ix:1")},
                                   {QStringLiteral("title"), QStringLiteral("Some.Release")},
                                   {QStringLiteral("isUsenet"), true}}};
    }
    bool stop(quint32 id) override { return id == 7; }
    bool remove(quint32 id) override { return id == 7; }
    void grab(quint32 searchId, const QString& resultId, const GrabOptions& o,
              std::function<void(const GrabResult&)> done) override
    {
        calls << QStringLiteral("grab:%1:%2:%3:%4:%5").arg(searchId).arg(resultId).arg(o.category).arg(o.priority).arg(o.paused);
        if (resultId == QStringLiteral("dup"))
            done({.target = QStringLiteral("usenet"), .error = QStringLiteral("Already downloaded"), .usenetOutcome = 4});
        else if (resultId == QStringLiteral("gone"))
            done({.error = QStringLiteral("The indexer returned no NZB.")});
        else
            done({.ok = true, .target = QStringLiteral("usenet"), .id = QStringLiteral("item-1"), .usenetOutcome = 0});
    }
    QString saveAccounts(const QList<IndexerConfig>& configs) override
    {
        for (const IndexerConfig& c : configs)
            if (!c.apiUrl().isValid() || c.url.contains(QStringLiteral("bad")))
                return QStringLiteral("not a usable URL");
        thePrefs.setIndexers(configs);   // no save: the test restores the list
        return {};
    }
    IndexerConfig tested;
    QString testAccount(const IndexerConfig& config, std::function<void(const TestResult&)> done) override
    {
        tested = config;
        if (config.url.contains(QStringLiteral("down")))
            done({.error = QStringLiteral("connection refused")});
        else
            done({.ok = true, .message = QStringLiteral("Fake — 3 categories.")});
        return {};
    }
};

/// A multipart/form-data body: text fields, then files as {field, file name, bytes}.
QByteArray multipartBody(const QByteArray& boundary, const QList<std::pair<QByteArray, QByteArray>>& fields,
                         const QList<std::tuple<QByteArray, QByteArray, QByteArray>>& files)
{
    QByteArray out;
    for (const auto& [name, value] : fields)
        out += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"\r\n\r\n" + value + "\r\n";
    for (const auto& [name, fileName, data] : files)
        out += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name + "\"; filename=\"" + fileName
               + "\"\r\nContent-Type: application/octet-stream\r\n\r\n" + data + "\r\n";
    return out + "--" + boundary + "--\r\n";
}

/// Records what the web server asked for. Categories 0-2 exist.
class FakeUsenetBackend final : public UsenetWebBackend {
public:
    QCborArray rows = fakeUsenetRows();
    mutable QStringList calls;
    bool pauseResult = true;
    UsenetWebAddResult nextAdd;
    QByteArray lastData;
    QString lastName;
    QString lastUrl;
    UsenetWebAddOptions lastOptions;

    bool available() const override { return true; }
    QCborArray queue() const override { return rows; }

    bool contains(const QString& id) const override
    {
        for (const auto& v : rows) {
            if (v.toMap().value(QStringLiteral("id")).toString() == id)
                return true;
        }
        return false;
    }

    QCborMap details(const QString& id) const override
    {
        calls << QStringLiteral("details:") + id;
        for (const auto& v : rows) {
            if (v.toMap().value(QStringLiteral("id")).toString() == id)
                return v.toMap();
        }
        return {};
    }

    QCborMap archiveEntries(const QString& id, int fileIndex) override
    {
        calls << QStringLiteral("entries:%1:%2").arg(id).arg(fileIndex);
        return QCborMap{{QStringLiteral("status"), 2}, {QStringLiteral("entries"), QCborArray{}}};
    }

    QCborMap downloadSplit() const override
    {
        return QCborMap{{QStringLiteral("maxDownloadKb"), 0},
                        {QStringLiteral("usenetLimitKb"), 0},
                        {QStringLiteral("ed2kBudgetKb"), 0},
                        {QStringLiteral("rate"), 1234},
                        {QStringLiteral("paused"), enginePaused}};
    }

    bool categoryExists(int category) const override { return category >= 0 && category < 3; }

    bool enginePaused = false;
    void setEnginePaused(bool paused) override
    {
        calls << QStringLiteral("engine:%1").arg(paused ? 1 : 0);
        enginePaused = paused;
    }

    QString setFilesSkipped(const QString& id, const QList<int>& files, bool skipped) override
    {
        QStringList indices;
        for (const int f : files)
            indices << QString::number(f);
        calls << QStringLiteral("%1:%2:%3")
                     .arg(skipped ? QStringLiteral("skip") : QStringLiteral("unskip"), id,
                          indices.join(QLatin1Char(',')));
        return {};
    }

    bool pause(const QString& id) override
    {
        calls << QStringLiteral("pause:") + id;
        return pauseResult;
    }
    bool resume(const QString& id) override
    {
        calls << QStringLiteral("resume:") + id;
        return true;
    }
    bool remove(const QString& id, bool deleteFiles) override
    {
        calls << QStringLiteral("remove:%1:%2")
                     .arg(id, deleteFiles ? QStringLiteral("true") : QStringLiteral("false"));
        return true;
    }
    int clearCompleted() override
    {
        calls << QStringLiteral("clearcompleted");
        return 1;
    }
    QCborMap inspectNzb(const QByteArray& data, const QString& name, QString& error) const override
    {
        calls << QStringLiteral("inspect:") + name;
        if (!data.startsWith("<nzb")) {
            error = QStringLiteral("Not an NZB");
            return {};
        }
        return {{QStringLiteral("name"), name},
                {QStringLiteral("files"), QCborArray{QCborMap{{QStringLiteral("index"), 0},
                                                              {QStringLiteral("name"), QStringLiteral("a.rar")}}}}};
    }
    bool setPriority(const QString& id, int priority) override
    {
        calls << QStringLiteral("priority:%1:%2").arg(id).arg(priority);
        return true;
    }
    bool setCategory(const QString& id, int category) override
    {
        calls << QStringLiteral("category:%1:%2").arg(id).arg(category);
        return true;
    }
    bool setPassword(const QString& id, const QString& password) override
    {
        calls << QStringLiteral("password:%1:%2").arg(id, password);
        return true;
    }
    QString recheck(const QString& id) override
    {
        calls << QStringLiteral("check:") + id;
        return {};
    }
    int applyCategoryAction(int category, UsenetWebCategoryAction action) override
    {
        calls << QStringLiteral("cat:%1:%2").arg(category).arg(int(action));
        return categoryExists(category) ? 1 : -1;
    }

    UsenetWebAddResult addNzb(const QByteArray& data, const QString& name,
                              const UsenetWebAddOptions& options) override
    {
        calls << QStringLiteral("add");
        lastData = data;
        lastName = name;
        lastOptions = options;
        return nextAdd;
    }

    void addNzbUrl(const QString& url, const UsenetWebAddOptions& options,
                   std::function<void(const UsenetWebAddResult&)> done) override
    {
        calls << QStringLiteral("addurl");
        lastUrl = url;
        lastOptions = options;
        // Later, like a real fetch, so the deferred reply is what gets tested.
        QTimer::singleShot(50, [done = std::move(done), r = nextAdd] { done(r); });
    }
};

/// Answers every web-UI lookup with text hostile to HTML, JS and the template
/// engine at once.
class HostileTranslator final : public QTranslator {
public:
    QString translate(const char* context, const char* source, const char*, int) const override
    {
        if (qstrcmp(context, kWebTranslationContext) != 0)
            return {};
        return QStringLiteral("<i>\"'[Session]{{Transfer}}&</i>") + QString::fromUtf8(source);
    }
    bool isEmpty() const override { return false; }
};

/// Language "xx": every web-UI string gets an "XX:" prefix.
class PrefixTranslator final : public QTranslator {
public:
    QString translate(const char* context, const char* source, const char*, int) const override
    {
        return qstrcmp(context, kWebTranslationContext) == 0
                   ? QStringLiteral("XX:") + QString::fromUtf8(source) : QString();
    }
    bool isEmpty() const override { return false; }
};

} // namespace


// ---------------------------------------------------------------------------
// Test fixture
// ---------------------------------------------------------------------------

/// Keeps nothing, so no session leaks from one request or test into the next.
class NoCookieJar : public QNetworkCookieJar {
public:
    using QNetworkCookieJar::QNetworkCookieJar;
    QList<QNetworkCookie> cookiesForUrl(const QUrl&) const override { return {}; }
    bool setCookiesFromUrl(const QList<QNetworkCookie>&, const QUrl&) override { return false; }
};

class tst_WebServer : public QObject {
    Q_OBJECT

public:
    tst_WebServer() = default;

private slots:
    void initTestCase();
    void cleanupTestCase();

    // Auth tests
    void authMissingKey();
    void authWrongKey();
    void authValidKey();

    // Stats tests
    void getStats();
    void saveFolderSpace_followsNetworks();

    // Downloads tests
    void getDownloadsEmpty();
    void getDownloadBadHash();
    void editDownload_pauseOnPreview();

    // Servers tests
    void getServers();

    // Connection tests
    void getConnection();

    // Friends tests
    void friendsLifecycle();

    // Shared files tests
    void getSharedFiles();

    // Preferences tests
    void getPreferences();
    void patchPreferences();
    void postSearch_offlineIsQueuedAndSaysSo();
    void deleteSearch_removesResults();
    void searchResults_leaveBlendedMetaRowsOut();
    void searchResultJson_torrentCatalogueCounts();

    // CORS tests
    void corsOptionsRequest();
    void corsAllowedOriginsOptIn();

    // Error tests
    void invalidEndpoint();

    // Web UI / REST API independence
    void restApiWithoutWebUi();
    void webUiWithoutRestApi();

    // Preview streaming — the channel behind the GUI's Preview action, and the
    // one route served whether or not either web surface is enabled.
    void previewRejectsAMissingOrWrongStreamToken();
    void previewRejectsABadFileIndex();
    void previewCarriesTheArchiveEntryFromTheQuery();
    void previewRejectsABadArchiveEntry();
    void previewWithoutATotalMustNotAnswerTheOpeningRequestWith200();
    void stopDropsPreviewsStillPending();
    void previewStreamsTheWholeRange();
    void previewWithoutARangeIsTheWholeFile();
    void previewStreamWaitsAtTheWriteHead();
    void previewStreamKeepsMovingAtAHole();
    void previewStreamEndsShortWhenTheItemGoes();
    void previewPassesHolesWhileNobodySends();
    void previewInABrowserWaitsInHolesHeadersSent();
    void playerPageOnlyForABrowserOpeningIt();
    void previewWaitsForBytesThatHaveNotArrivedYet();
    void usenetPreviewFetchesWithSeekingOff();
    void hosterPreviewFetchesWithSeekingOff();
    void hosterPreviewRefusesWhatNoPlayerTakes();
    void previewGivesUpWhenTheItemDisappears();
    void previewStitchesAReadAcrossTwoFiles();
    void previewRefusesAnUnstreamableReleaseAtOnce();
    void previewTakesAPieceWithNoLengthFromTheFileOnDisk();
    void previewEndProbeIsNotWaitedOut();
    void previewRangeForms_data();
    void previewRangeForms();
    void previewSuffixRangeWaitsAtTheTail();
    void previewSuffixRangeInABrowserSendsHeadersFirst();
    void previewSuffixRangeWithoutATotal();
    void previewWaitGoesOnWhileTheDownloadGrows();
    void ed3kPreviewSeekWaitsForTheBytesWhenSeekingIsOn();
    void ed3kPreviewSeekSteersFromTheNewestPlayerOnly();
    void ed3kPreviewIgnoresTheStreamResolverWhenSeekingIsOff();
    void previewOfAFinishedFileOnASlowDrive();
    void torrentPreviewWaitsAndFetches();
    void torrentPreviewOfASkippedFileIsRefused();
    void archiveContents_restAndPage();
    void previewLinksCarryAWorkingToken();

    // Graphs page data
    // Incoming folder browsing — the remote core's stand-in for the file manager
    void incomingRejectsAMissingOrWrongStreamToken();
    void incomingListingShowsFilesAndFolders();
    void incomingListsTheUsenetFolderAsItsOwnRoot();
    void incomingRefusesToEscapeTheIncomingDir();
    void incomingNeverServesTheConfigFolder();
    void incomingDownloadSendsTheWholeFileAsAnAttachment();
    void incomingLinksKeepAPercentInTheName();
    void contentDispositionQuotesTheName();
    void incomingStreamHonoursARangeRequest();
    void incomingStreamServesABoundedRangeWithoutCapping();
    void incomingStreamServesASuffixRange();
    void incomingStreamRejectsARangeItCannotSatisfy();
    void incomingPlayerWarnsAboutAnUnplayableContainer();
    void incomingDetectsAFileWhoseBytesContradictItsName();
    void incomingListingMarksTheFilesThatAreNotWhatTheyClaim();
    void incomingListingDrawsTheSameMarksAsEveryOtherList();
    void everySpriteTokenTheTemplateAsksForExists();
    void aCustomTemplateOverridesAssetsOneFileAtATime();
    void assetsComeFromTheBundleWhenConfigIsEmpty();
    void aConfigFileOverridesTheBundledAsset();
    void swaggerIsServedFromTheBundle();
    void templateFallsBackToTheBundle();
    void theTemplateRowsAskForPerFileIcons();
    void theTemplateLeavesSizeAndRateUnitsToTheValue();

    void graphVars_carryTheSeriesOldestFirst();
    void graphVars_ratesAreBytesPerSecond();
    void graphVars_pointsStayInsideTheViewBox();
    void graphVars_withNoSamplesAreEmpty();

    // Usenet — the web page and the REST API
    void usenetPageRendersTheQueueEscaped();
    void usenetListFragmentFiltersAndSorts();
    void usenetActionsNeedAnAdminSession();
    void usenetAddFromThePageCarriesBytesAndOptions();
    void usenetPageWithoutBackendSaysUnavailable();
    void webEd2kActionRefusesAMetaHash();
    void webSession_isACookieNotAUrlParameter();
    void streamToken_differsPerPageRender();
    void streamToken_guestSessionCanPreview();
    void streamToken_revokedOnLogout();
    void streamToken_idleExpiry();
    void streamToken_guiTokenRotatesOnRestart();
    void post_oversizedBodyBeforeLoginIs413();
    void post_largeNzbWithSessionIsAccepted();
    void apiKey_backsOffAfterFailures();
    void webActions_needAPostFromOurOwnPages();
    void webLogin_backsOffAfterRepeatedFailures();
    void loginBackoff_timeline();
    void webOptionsForm_savesOrChangesNothing();
    void rest_emptyApiKeyLetsNobodyIn();
    void arr_qbitLoginAndTorznab();
#ifdef EMULE_HAVE_BITTORRENT
    void arr_qbitRealTorrents();
#endif
    void rest_patchPreferencesIsAllOrNothing();
    void rest_patchPortsReportsListenPorts();
    void rest_patchReportsRatioCappedDownload();
    void rest_unknownSearchResultsIs404();
    void log_masksTokensAndSecretHeaders();
    void https_withoutAUsableCertificateServesNothing();
    void https_servesRsaAndEcKeys_data();
    void https_servesRsaAndEcKeys();
    void configFromPreferences_differsOnlyOnWhatTheServerUses();
    void webSearchForm_offlineSaysItWaits();
    void webSearchForm_keepsTheNetworkBoxes();
    void webHosterPage_listsAndActs();
    void webHosterPage_packagesHoldTheirItems();
#ifdef EMULE_HAVE_BITTORRENT
    void webTorrentsPage_listsAndActs();
#endif
    // Web UI: live parts, filters, bulk actions, add anywhere, new pages, header poll
    void webUi_pagesMarkTheirLivePartsAndFilters();
    void webUi_livePollKeepsItsStreamToken();
    void webUi_statusNeedsASessionAndListsFinishedDownloads();
    void webUi_manifestOpensMagnetLinksOnAddLink();
    void webUi_addLinkSurvivesTheLogin();
    void webUi_ticketSignsInOnce();
    void webUi_addRoutesEachLinkToItsNetwork();
    void webUi_guestsCannotAdd();
    void webUi_transferActsOnEveryTickedFile();
    void webUi_addLinksFilesIntoCategory();
    void webUi_speedMenuSetsTheLimits();
    void webUi_messagesShowTheConversationEscaped();
    void webUi_friendsAddAndRemove();
    void webUi_remoteGuiScriptForAdminsWithoutToken();
    void webUi_schedulerAddsTogglesAndRemoves();
    void webUi_ed3kDownloadsAreInTransfers();
    // Operation table: new routes, validation, OpenAPI, events, MCP
    void api_healthNeedsNoKeyAndRepliesCarryTheContractVersion();
    void api_unknownRouteIsAJsonError();
    void api_validationRejectsWhatTheTableDoesNotDeclare();
    void api_destructiveCallsNeedConfirm();
    void api_downloadsAddEditAndClear();
    void api_serversLifecycle();
    void api_categoriesThroughTheBackend();
    void api_preferenceSchemaHoldsNoSecrets();
    void api_logsFilterAndResume();
    void api_overviewRoutesAnswer();
    void api_openApiDescribesEveryRoute();
    void api_checkedInOpenApiIsCurrent();
    void api_playgroundIsLocalAndFollowsTheRestSwitch();
    void api_eventsStreamResumeAndReset();
    void listen_refusesPortHeldOnLoopback();
    void listen_previewOnlyLeavesAHeldPort_data();
    void listen_previewOnlyLeavesAHeldPort();
    void mcp_isItsOwnSwitch();
    void mcp_discoverListAndCall();
    void mcp_refusesStrangers();
    void mcp_readOnlyMode();
    void mcp_perRequestRevision();
    void mcp_stdioBridgeRoundTrip();

    void restUsenetListNeedsKeyAndReturnsRows();
    void restUsenetStatsIsNotShadowedByItemRoute();
    void restUsenetItemActionsAndErrors();
    void restUsenetPatchAndDelete();
    void restUsenetAddRawAndUrl();
    void restUsenetWithoutBackendIs503();
    void restUsenetClearCompletedAndInspect();
    void restUsenetAbsentWhenRestDisabled();
    void restHosterRoutes();
    void restHosterProxyRoutes();
    void restEd3kRoutes();
    void restIndexerRoutes();
    void restIndexerAccounts();
    void restSharedEditChecksInput();
    void restSharedHashingAndSimilar();
    void restKnownHashes();
    void restMediaInfo();
    void restMoveAnyNetwork();
    void restSharedRemoveNeedsConfirm();
    void searchRowsTellMediaNamesAndComments();
    void restArchiveExtract();
    void restBackupConfig();
    void theUsenetTemplateHasItsSections();

    // Torrents (only a BitTorrent build has the routes)
#ifdef EMULE_HAVE_BITTORRENT
    void restTorrentsListFiltersAndHidesPieceMap();
    void restTorrentsGetAndLists();
    void restTorrentsActionsAndRemove();
    void restTorrentsEditOptionsFilesTrackers();
    void restTorrentsDefaultTrackers();
    void restTorrentsAdd();
    void restTorrentsOffOrWithoutBackend();
#else
    void restTorrentsAbsentWithoutBitTorrent();
#endif

    // Template engine, escaping and languages
    void templateEngineSubstitutesInOnePass();
    void templateMarkersEscapeHostileTranslations();
    void templateMarkersMatchTheStringsHeader();
    void pagesEscapeHostileServerLogAndShareText();
    void languageOverrideIsPerSession();
    void shippedGermanTranslatesTheWebContext();

private:
    // Helper: send HTTP request and block until response
    struct Response {
        int statusCode = 0;
        QJsonDocument json;
        QByteArray rawBody;
        QMap<QString, QString> headers;
    };

    Response sendRequest(const QByteArray& method, const QString& path,
                         const QByteArray& body = {},
                         bool includeAuth = true);

    /// GET with an optional Range header and no X-Api-Key. Preview authenticates
    /// with the stream token instead, so sending the API key would prove nothing.
    Response sendRanged(const QString& path, const QByteArray& range);

    QString baseUrl() const;

    // Blocking GET against an arbitrary port; returns the HTTP status code.
    // Used by the independence tests, which spin up their own servers.
    int rawGetStatus(uint16 port, const QString& path, bool withKey);
    QString rawGetBody(uint16 port, const QString& path);

    // Start a throwaway WebServer with the given UI/REST flags on a random port,
    // wired to the shared fixture dependencies. Caller owns and must stop it.
    std::unique_ptr<WebServer> startServer(
        bool webUiEnabled, bool restApiEnabled, const QString& templatePath = QString(),
        const std::function<void(WebServer&, WebServerConfig&)>& tweak = {});

    /// A web-UI server on the real template, with @p backend, an admin login
    /// ("admin-pw") and a guest one ("guest-pw").
    std::unique_ptr<WebServer> startUsenetUi(UsenetWebBackend* backend);

    /// Log in through the form; the session id, or empty.
    QString webLogin(uint16 port, const QString& password);

    /// Any method, body, content type and headers, against any port. No API key.
    Response sendRaw(uint16 port, const QByteArray& method, const QString& path,
                     const QByteArray& body = {}, const QByteArray& contentType = {},
                     const QList<std::pair<QByteArray, QByteArray>>& headers = {});

    /// One MCP request the way a client sends it: the revision added to
    /// params._meta and mirrored, with method and tool name, into headers.
    Response mcpPost(uint16 port, const QByteArray& body,
                     QList<std::pair<QByteArray, QByteArray>> headers);

    std::unique_ptr<WebServer>     m_webServer;
    std::unique_ptr<Statistics>    m_stats;
    std::unique_ptr<FriendList>    m_friendList;
    std::unique_ptr<ServerList>    m_serverList;
    std::unique_ptr<ServerConnect> m_serverConnect;
    std::unique_ptr<DownloadQueue> m_downloadQueue;
    std::unique_ptr<UploadQueue>   m_uploadQueue;
    std::unique_ptr<KnownFileList>  m_knownFiles;
    std::unique_ptr<SharedFileList> m_sharedFiles;
    std::unique_ptr<SearchList>    m_searchList;
    std::unique_ptr<Preferences>   m_preferences;

    /// A throwaway Incoming folder for the browse routes, with one of everything
    /// they distinguish: a subfolder, a browser-playable video, one that is not,
    /// a plain file, and a file too large for the preview cap.
    void buildIncomingTree();
    QString incomingUrl(const QString& path, const QString& key = {},
                        const QString& value = {}) const;

    FakeApiBackend m_apiBackend;
    ApiEventHub m_eventHub;

    QNetworkAccessManager m_nam;
    QString m_apiKey = QStringLiteral("test-secret-key-12345");
    uint16 m_port = 0;

    std::unique_ptr<QTemporaryDir> m_incoming;
    QByteArray m_bigFileBytes;
};

// ---------------------------------------------------------------------------
// Setup / teardown
// ---------------------------------------------------------------------------

void tst_WebServer::initTestCase()
{
    m_nam.setCookieJar(new NoCookieJar(&m_nam));
    // A redirect is an answer to look at (login sets its cookie on one).
    m_nam.setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
    m_stats = std::make_unique<Statistics>();
    m_friendList = std::make_unique<FriendList>();
    m_serverList = std::make_unique<ServerList>();
    m_serverConnect = std::make_unique<ServerConnect>(*m_serverList);
    m_downloadQueue = std::make_unique<DownloadQueue>();
    m_uploadQueue = std::make_unique<UploadQueue>();
    m_knownFiles = std::make_unique<KnownFileList>();
    m_sharedFiles = std::make_unique<SharedFileList>(m_knownFiles.get());
    m_searchList = std::make_unique<SearchList>();
    m_preferences = std::make_unique<Preferences>();

    m_webServer = std::make_unique<WebServer>();
    m_webServer->setStatistics(m_stats.get());
    m_webServer->setFriendList(m_friendList.get());
    m_webServer->setServerList(m_serverList.get());
    m_webServer->setServerConnect(m_serverConnect.get());
    m_webServer->setDownloadQueue(m_downloadQueue.get());
    m_webServer->setUploadQueue(m_uploadQueue.get());
    m_webServer->setSharedFileList(m_sharedFiles.get());
    m_webServer->setSearchList(m_searchList.get());
    m_webServer->setPreferences(m_preferences.get());
    // no bundle: what is served comes from the fixture's config dir only
    m_webServer->setBundleDir(QString());

    // The actions go through the shared core operations, which work on theApp.
    theApp.downloadQueue = m_downloadQueue.get();
    theApp.uploadQueue = m_uploadQueue.get();
    theApp.serverList = m_serverList.get();
    theApp.serverConnect = m_serverConnect.get();
    theApp.sharedFileList = m_sharedFiles.get();
    theApp.searchList = m_searchList.get();
    theApp.friendList = m_friendList.get();

    m_apiBackend.prefs = m_preferences.get();
    m_webServer->setApiBackend(&m_apiBackend);
    m_webServer->setEventHub(&m_eventHub);

    buildIncomingTree();

    WebServerConfig config;
    config.enabled = true;
    config.restApiEnabled = true;
    config.port = 0;
    // Loopback, not all interfaces: on macOS port 0 on the wildcard can hand out a
    // port another program already listens on at 127.0.0.1, which then gets our requests.
    config.listenAddress = QStringLiteral("127.0.0.1");
    config.apiKey = m_apiKey;
    config.rateLimitPerSecond = 0;   // tests fire requests back to back

    QSignalSpy spy(m_webServer.get(), &WebServer::started);
    QVERIFY(m_webServer->start(config));
    QVERIFY(m_webServer->isRunning());

    m_port = m_webServer->port();
    QVERIFY(m_port > 0);
}

void tst_WebServer::cleanupTestCase()
{
    m_webServer->stop();
    QVERIFY(!m_webServer->isRunning());

    theApp.downloadQueue = nullptr;
    theApp.uploadQueue = nullptr;
    theApp.serverList = nullptr;
    theApp.serverConnect = nullptr;
    theApp.sharedFileList = nullptr;
    theApp.searchList = nullptr;
    theApp.friendList = nullptr;
}

// ---------------------------------------------------------------------------
// Helper
// ---------------------------------------------------------------------------

QString tst_WebServer::baseUrl() const
{
    return QStringLiteral("http://127.0.0.1:%1").arg(m_port);
}

tst_WebServer::Response tst_WebServer::sendRequest(
    const QByteArray& method, const QString& path,
    const QByteArray& body, bool includeAuth)
{
    QNetworkRequest req(QUrl(baseUrl() + path));
    req.setHeader(QNetworkRequest::ContentTypeHeader, QByteArrayLiteral("application/json"));
    if (includeAuth)
        req.setRawHeader(QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8());

    QNetworkReply* reply = nullptr;
    if (method == QByteArrayLiteral("GET"))
        reply = m_nam.get(req);
    else if (method == QByteArrayLiteral("POST"))
        reply = m_nam.post(req, body);
    else if (method == QByteArrayLiteral("PATCH") || method == QByteArrayLiteral("PUT"))
        reply = m_nam.sendCustomRequest(req, method, body);
    else if (method == QByteArrayLiteral("DELETE"))
        reply = m_nam.deleteResource(req);
    else if (method == QByteArrayLiteral("OPTIONS"))
        reply = m_nam.sendCustomRequest(req, QByteArrayLiteral("OPTIONS"));
    else
        reply = m_nam.sendCustomRequest(req, method);

    // Block until finished (with timeout)
    if (!reply->isFinished()) {
        QEventLoop loop;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(5000, &loop, &QEventLoop::quit);
        loop.exec();
    }

    Response resp;
    resp.statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    resp.rawBody = reply->readAll();
    resp.json = QJsonDocument::fromJson(resp.rawBody);

    for (const auto& header : reply->rawHeaderList())
        resp.headers[QString::fromUtf8(header)] = QString::fromUtf8(reply->rawHeader(header));

    reply->deleteLater();
    return resp;
}

tst_WebServer::Response tst_WebServer::sendRanged(const QString& path, const QByteArray& range)
{
    QNetworkRequest req(QUrl(baseUrl() + path));
    if (!range.isEmpty())
        req.setRawHeader(QByteArrayLiteral("Range"), range);

    QNetworkReply* reply = m_nam.get(req);
    if (!reply->isFinished()) {
        QEventLoop loop;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(30000, &loop, &QEventLoop::quit);
        loop.exec();
    }

    Response resp;
    resp.statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    resp.rawBody = reply->readAll();
    // Lower-cased keys: HTTP header names are case-insensitive and Qt does not
    // promise the casing it hands back, so matching on "Content-Range" silently
    // finds nothing.
    for (const auto& header : reply->rawHeaderList()) {
        resp.headers[QString::fromUtf8(header).toLower()] =
            QString::fromUtf8(reply->rawHeader(header));
    }

    reply->deleteLater();
    return resp;
}

// ---------------------------------------------------------------------------
// Auth tests
// ---------------------------------------------------------------------------

void tst_WebServer::authMissingKey()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/stats"), {}, false);
    QCOMPARE(resp.statusCode, 401);
    QVERIFY(resp.json.object().contains(QStringLiteral("error")));
}

void tst_WebServer::authWrongKey()
{
    QNetworkRequest req(QUrl(baseUrl() + QStringLiteral("/api/v1/stats")));
    req.setRawHeader(QByteArrayLiteral("X-Api-Key"), QByteArrayLiteral("wrong-key"));

    auto* reply = m_nam.get(req);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    if (!reply->isFinished())
        QVERIFY(finished.wait(5000));

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    QCOMPARE(status, 401);
    reply->deleteLater();
}

void tst_WebServer::authValidKey()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/stats"));
    QCOMPARE(resp.statusCode, 200);
    QVERIFY(resp.json.isObject());
}

// ---------------------------------------------------------------------------
// Stats tests
// ---------------------------------------------------------------------------

void tst_WebServer::getStats()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/stats"));
    QCOMPARE(resp.statusCode, 200);

    auto obj = resp.json.object();
    QVERIFY(obj.contains(QStringLiteral("rateDown")));
    QVERIFY(obj.contains(QStringLiteral("rateUp")));
    QVERIFY(obj.contains(QStringLiteral("sessionReceivedBytes")));
    QVERIFY(obj.contains(QStringLiteral("sessionSentBytes")));
    for (const char* key : {"avgDownSession", "avgUpSession", "maxDownAvg", "maxUpAvg",
                            "avgDownTime", "avgUpTime", "cumDownAvg", "cumUpAvg",
                            "maxCumDown", "maxCumUp", "maxCumDownAvg", "maxCumUpAvg"})
        QVERIFY2(obj.value(QLatin1StringView(key)).isDouble(), key);
    // #165: the incoming folder is always listed
    const QJsonObject incoming =
        obj.value(QStringLiteral("saveFolderSpace")).toObject().value(QStringLiteral("incoming")).toObject();
    QCOMPARE(incoming.value(QStringLiteral("path")).toString(), thePrefs.incomingDir());
}

// #165: a row per network that is on; the torrent row falls back to incoming
void tst_WebServer::saveFolderSpace_followsNetworks()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString incomingBefore = thePrefs.incomingDir();
    const bool btBefore = thePrefs.btEnabled();
    const bool usenetBefore = thePrefs.usenetEnabled();
    const QString btDirBefore = thePrefs.btDownloadDir();
    const auto restore = qScopeGuard([&] {
        thePrefs.setIncomingDir(incomingBefore);
        thePrefs.setBtEnabled(btBefore);
        thePrefs.setUsenetEnabled(usenetBefore);
        thePrefs.setBtDownloadDir(btDirBefore);
    });
    thePrefs.setIncomingDir(dir.path());
    thePrefs.setBtDownloadDir({});
    thePrefs.setUsenetEnabled(false);

    const auto keys = [] {
        QStringList out;
        for (const auto& r : saveFolderSpace())
            out.append(r.key);
        return out;
    };
    thePrefs.setBtEnabled(false);
    QVERIFY(!keys().contains(QStringLiteral("torrent")));
    QCOMPARE(keys().first(), QStringLiteral("incoming"));

    thePrefs.setBtEnabled(true);
    const auto rows = saveFolderSpace();
    const auto torrent = std::ranges::find(rows, QStringLiteral("torrent"), &SaveFolderSpace::key);
    QVERIFY(torrent != rows.end());
    QCOMPARE(torrent->path, dir.path());   // empty torrent folder = incoming

    // measured on a worker: the first read may have nothing yet
    QTRY_VERIFY(saveFolderSpace().front().free.has_value());
    QVERIFY(*saveFolderSpace().front().free > 0);

    const QCborMap cbor = saveFolderSpaceToCbor(saveFolderSpace());
    QCOMPARE(cbor.value(QStringLiteral("incoming")).toMap().value(QStringLiteral("path")).toString(), dir.path());
    QVERIFY(cbor.value(QStringLiteral("torrent")).toMap().value(QStringLiteral("free")).isInteger());

    // a gone Usenet folder falls back to incoming, tested on the worker, not the caller
    const QString usenetDirBefore = thePrefs.usenetDownloadDir();
    const auto restoreUsenet = qScopeGuard([&] { thePrefs.setUsenetDownloadDir(usenetDirBefore); });
    const QString gone = dir.filePath(QStringLiteral("unmounted/usenet"));
    thePrefs.setUsenetDownloadDir(gone);
    thePrefs.setUsenetEnabled(true);
    const auto usenetRow = [] {
        const auto all = saveFolderSpace();
        const auto it = std::ranges::find(all, QStringLiteral("usenet"), &SaveFolderSpace::key);
        return it != all.end() ? *it : SaveFolderSpace{};
    };
    QCOMPARE(usenetRow().key, QStringLiteral("usenet"));
    QTRY_COMPARE(usenetRow().path, dir.path());
    QTRY_VERIFY(usenetRow().free.has_value());
}

// ---------------------------------------------------------------------------
// Downloads tests
// ---------------------------------------------------------------------------

void tst_WebServer::getDownloadsEmpty()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/downloads"));
    QCOMPARE(resp.statusCode, 200);
    const QJsonObject page = resp.json.object();
    QCOMPARE(page.value(QStringLiteral("items")).toArray().size(), 0);
    QCOMPARE(page.value(QStringLiteral("total")).toInt(-1), 0);
    QCOMPARE(page.value(QStringLiteral("offset")).toInt(-1), 0);
    QCOMPARE(page.value(QStringLiteral("limit")).toInt(), 100);
}

void tst_WebServer::getDownloadBadHash()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/downloads/badhash"));
    QCOMPARE(resp.statusCode, 400);
}

void tst_WebServer::editDownload_pauseOnPreview()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QStringList savedTemp = thePrefs.tempDirs();
    const auto restore = qScopeGuard([&] {
        m_downloadQueue->deleteAll();
        thePrefs.setTempDirs(savedTemp);
    });
    thePrefs.setTempDirs({temp.path()});
    const auto add = [&](const QString& name, uint8 first) {
        uint8 hash[16]{first, 9, 8, 7};
        auto* f = new PartFile;
        f->setFileName(name);
        f->setFileSize(20'000'000);
        f->setFileHash(hash);
        const bool made = f->createPartFile(temp.path());
        m_downloadQueue->addDownload(f);
        return made ? f : nullptr;
    };
    PartFile* film = add(QStringLiteral("film.avi"), 0x81);
    PartFile* text = add(QStringLiteral("notes.txt"), 0x82);
    QVERIFY(film && text);
    const auto patch = [&](const PartFile* f, const QByteArray& body) {
        return sendRequest("PATCH", QStringLiteral("/api/v1/downloads/") + md4str(f->fileHash()), body);
    };

    film->pauseFile();   // #355: the setting shows while paused
    Response r = patch(film, "{\"pauseOnPreview\":true}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("isPaused")).toBool());
    QVERIFY(r.json.object().value(QStringLiteral("pauseOnPreview")).toBool());
    QVERIFY(!film->previewPrio());   // not sent, not touched
    r = patch(film, "{\"previewFirst\":true}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(film->pauseOnPreview());
    r = patch(film, "{\"pauseOnPreview\":false}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(!r.json.object().value(QStringLiteral("pauseOnPreview")).toBool());

    // No preview of a text file; nothing is changed, the name neither
    QCOMPARE(patch(text, "{\"pauseOnPreview\":true}").statusCode, 409);
    QCOMPARE(patch(film, "{\"name\":\"film.txt\",\"pauseOnPreview\":true}").statusCode, 409);
    QCOMPARE(film->fileName(), QStringLiteral("film.avi"));
    QCOMPARE(patch(text, "{\"pauseOnPreview\":false}").statusCode, 200);
}

// ---------------------------------------------------------------------------
// Servers tests
// ---------------------------------------------------------------------------

void tst_WebServer::getServers()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/servers"));
    QCOMPARE(resp.statusCode, 200);
    QVERIFY(resp.json.object().value(QStringLiteral("items")).isArray());
}

// ---------------------------------------------------------------------------
// Connection tests
// ---------------------------------------------------------------------------

void tst_WebServer::getConnection()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/connection"));
    QCOMPARE(resp.statusCode, 200);

    auto obj = resp.json.object();
    QVERIFY(obj.contains(QStringLiteral("isConnected")));
    QVERIFY(obj.contains(QStringLiteral("isConnecting")));
    QCOMPARE(obj[QStringLiteral("netBlocked")].toBool(), false);

    // The selected interface is missing: said so, and a connect is refused with the reason.
    const QString before = thePrefs.bindAddress();
    thePrefs.setBindAddress(QStringLiteral("vpn-not-there0"));
    const auto restore = qScopeGuard([&] {
        thePrefs.setBindAddress(before);
        BindAddress::refresh();
    });
    obj = sendRequest(QByteArrayLiteral("GET"), QStringLiteral("/api/v1/connection")).json.object();
    QCOMPARE(obj[QStringLiteral("netBlocked")].toBool(), true);
    QVERIFY(obj[QStringLiteral("netBlockReason")].toString().contains(QStringLiteral("vpn-not-there0")));

    const auto refused = sendRequest(QByteArrayLiteral("POST"), QStringLiteral("/api/v1/connection/connect"));
    QCOMPARE(refused.statusCode, 409);
}

// ---------------------------------------------------------------------------
// Friends tests
// ---------------------------------------------------------------------------

void tst_WebServer::friendsLifecycle()
{
    // An API change is saved at once, like the IPC path (emfriends.met).
    QTemporaryDir friendsDir;
    QVERIFY(friendsDir.isValid());
    const QString savedConfigDir = m_preferences->configDir();
    m_preferences->setConfigDir(friendsDir.path());
    const auto restoreConfigDir = qScopeGuard([&] { m_preferences->setConfigDir(savedConfigDir); });
    const QString friendsMet = friendsDir.filePath(QStringLiteral("emfriends.met"));

    // GET — initially empty
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/friends"));
    QCOMPARE(resp.statusCode, 200);
    QVERIFY(resp.json.object().value(QStringLiteral("items")).isArray());
    const auto initialCount = resp.json.object().value(QStringLiteral("total")).toInt();

    // POST — add a friend
    QJsonObject friendObj{
        {QStringLiteral("name"), QStringLiteral("TestFriend")},
        {QStringLiteral("ip"),   0x7F000001},  // 127.0.0.1
        {QStringLiteral("port"), 4662},
    };
    resp = sendRequest(QByteArrayLiteral("POST"),
                       QStringLiteral("/api/v1/friends"),
                       QJsonDocument(friendObj).toJson(QJsonDocument::Compact));
    // Should either succeed (200) or fail gracefully (400)
    QVERIFY(resp.statusCode == 200 || resp.statusCode == 400);

    if (resp.statusCode == 200) {
        auto addedFriend = resp.json.object();
        QVERIFY(addedFriend.contains(QStringLiteral("name")));
        QTRY_VERIFY(QFile::exists(friendsMet));

        resp = sendRequest(QByteArrayLiteral("GET"),
                           QStringLiteral("/api/v1/friends"));
        QCOMPARE(resp.statusCode, 200);
        QCOMPARE(resp.json.object().value(QStringLiteral("items")).toArray().size(), initialCount + 1);

        // No hash: removed by address + port, as listed (#72)
        const QString byAddr = QStringLiteral("/api/v1/friends/%1/4662")
                                   .arg(addedFriend.value(QStringLiteral("addr")).toString());
        resp = sendRequest(QByteArrayLiteral("DELETE"), byAddr);
        QCOMPARE(resp.statusCode, 200);
        resp = sendRequest(QByteArrayLiteral("GET"),
                           QStringLiteral("/api/v1/friends"));
        QCOMPARE(resp.json.object().value(QStringLiteral("items")).toArray().size(), initialCount);
        resp = sendRequest(QByteArrayLiteral("DELETE"), byAddr);
        QCOMPARE(resp.statusCode, 404);
    }
}

// ---------------------------------------------------------------------------
// Shared files tests
// ---------------------------------------------------------------------------

void tst_WebServer::getSharedFiles()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/shared"));
    QCOMPARE(resp.statusCode, 200);
    QVERIFY(resp.json.object().value(QStringLiteral("items")).isArray());
}

// ---------------------------------------------------------------------------
// Preferences tests
// ---------------------------------------------------------------------------

void tst_WebServer::getPreferences()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/preferences"));
    QCOMPARE(resp.statusCode, 200);

    auto obj = resp.json.object();
    QVERIFY(obj.contains(QStringLiteral("nick")));
    QVERIFY(obj.contains(QStringLiteral("maxUpload")));
    QVERIFY(obj.contains(QStringLiteral("maxDownload")));
}

void tst_WebServer::patchPreferences()
{
    QJsonObject patch{
        {QStringLiteral("nick"), QStringLiteral("WebTestNick")},
    };
    auto resp = sendRequest(QByteArrayLiteral("PATCH"),
                            QStringLiteral("/api/v1/preferences"),
                            QJsonDocument(patch).toJson(QJsonDocument::Compact));
    QCOMPARE(resp.statusCode, 200);

    auto obj = resp.json.object();
    QCOMPARE(obj[QStringLiteral("nick")].toString(), QStringLiteral("WebTestNick"));

    QCOMPARE(m_preferences->nick(), QStringLiteral("WebTestNick"));
}

// Nothing is connected here: a search cannot go out, and saying "here is your id"
// would leave the caller polling an id nobody asked anything for.
// A search that cannot go out yet used to be an idle id (then a 409). Now it is
// taken — 202 — and waits: it is sent once the network is there.
void tst_WebServer::postSearch_offlineIsQueuedAndSaysSo()
{
    const std::pair<const char*, const char*> cases[] = {
        {"ed2kServer", "waiting-for-server-connection"},
        {"kad", "waiting-for-kad"},
        {"automatic", "waiting-for-connection"},
    };
    for (const auto& [type, reason] : cases) {
        const QJsonObject body{
            {QStringLiteral("expression"), QStringLiteral("holiday")},
            {QStringLiteral("type"), QString::fromLatin1(type)},
        };
        const auto resp = sendRequest(QByteArrayLiteral("POST"), QStringLiteral("/api/v1/search"),
                                      QJsonDocument(body).toJson(QJsonDocument::Compact));
        QVERIFY2(resp.statusCode == 202, type);
        const QJsonObject taken = resp.json.object();
        QCOMPARE(taken[QStringLiteral("state")].toString(), QStringLiteral("queued"));
        QCOMPARE(taken[QStringLiteral("reason")].toString(), QString::fromLatin1(reason));
        QCOMPARE(taken[QStringLiteral("type")].toString(), QString::fromLatin1(type));

        // The id is real: its results route answers, with the state.
        const auto id = static_cast<uint32>(taken[QStringLiteral("searchID")].toInteger());
        QVERIFY(m_searchList->hasSearch(id));
        const auto results = sendRequest(QByteArrayLiteral("GET"),
                                         QStringLiteral("/api/v1/search/%1/results").arg(id));
        QCOMPARE(results.statusCode, 200);
        QCOMPARE(results.json.object()[QStringLiteral("state")].toString(), QStringLiteral("queued"));
        QCOMPARE(results.json.object()[QStringLiteral("reason")].toString(),
                 QString::fromLatin1(reason));

        // Asking the same again is the same search, not a second one.
        const auto again = sendRequest(QByteArrayLiteral("POST"), QStringLiteral("/api/v1/search"),
                                       QJsonDocument(body).toJson(QJsonDocument::Compact));
        QCOMPARE(static_cast<uint32>(again.json.object()[QStringLiteral("searchID")].toInteger()), id);

        QCOMPARE(sendRequest(QByteArrayLiteral("DELETE"),
                             QStringLiteral("/api/v1/search/%1").arg(id)).statusCode, 200);
        QVERIFY(!m_searchList->queue().status(id));
    }

    // What can never be sent is still an error.
    const QJsonObject tooShort{
        {QStringLiteral("expression"), QStringLiteral("ab")},
        {QStringLiteral("type"), QStringLiteral("kad")},
    };
    const auto refused = sendRequest(QByteArrayLiteral("POST"), QStringLiteral("/api/v1/search"),
                                     QJsonDocument(tooShort).toJson(QJsonDocument::Compact));
    QCOMPARE(refused.statusCode, 409);
    QVERIFY(!refused.json.object()[QStringLiteral("error")].toObject()
                 [QStringLiteral("message")].toString().isEmpty());

    const QJsonObject bad{
        {QStringLiteral("expression"), QStringLiteral("holiday")},
        {QStringLiteral("type"), QStringLiteral("carrier-pigeon")},
    };
    QCOMPARE(sendRequest(QByteArrayLiteral("POST"), QStringLiteral("/api/v1/search"),
                         QJsonDocument(bad).toJson(QJsonDocument::Compact)).statusCode, 400);
}

void tst_WebServer::searchResults_leaveBlendedMetaRowsOut()
{
    SearchParams params;
    params.type = SearchType::Ed2kServer;
    const uint32 id = m_searchList->newSearch({}, params);
    const auto cleanup = qScopeGuard([&] { m_searchList->removeResults(id); });

    // an eD2K row, and a torrent row a server's catalogue added beside it
    auto* ed2k = new SearchFile;
    uint8 plain[16]{};
    plain[0] = 0x42;
    ed2k->setFileHash(plain);
    ed2k->setFileName(QStringLiteral("plain.avi"), true);
    ed2k->setFileSize(1000);
    m_searchList->addMetaSearchResult(id, ed2k);

    uint8 metaHash[16] = {0xED, 0x2B, 0x01, 0x10, 0xFF, 0xFF, 0x1E, 0x1B, 0x36, 0x20, 0xAD, 0xE2, 0xAF, 0x9D, 0x6E, 0x01};
    SafeMemFile mem;
    mem.write(metaHash, 16);
    mem.writeUInt32(0);
    mem.writeUInt16(0);
    mem.writeUInt32(5);
    Tag(FT_FILENAME, QStringLiteral("catalogue.mkv")).writeNewEd2kTag(mem, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{700000000}).writeNewEd2kTag(mem);
    Tag(FT_META_KIND, uint32{1}).writeNewEd2kTag(mem);
    Tag(FT_META_VERSION, uint32{1}).writeNewEd2kTag(mem);
    Tag(FT_META_FILEINDEX, uint32{0xFFFFFFFF}).writeNewEd2kTag(mem);
    const QByteArray data = mem.takeBuffer();
    SafeMemFile in(data);
    auto* meta = new SearchFile(in, true);
    QVERIFY(meta->isMetaResult());
    m_searchList->addMetaSearchResult(id, meta);
    QCOMPARE(m_searchList->resultCount(id), uint32{2});

    const auto results = sendRequest(QByteArrayLiteral("GET"), QStringLiteral("/api/v1/search/%1/results").arg(id));
    QCOMPARE(results.statusCode, 200);
    const QJsonArray items = results.json.object()[QStringLiteral("items")].toArray();
    QCOMPARE(items.size(), 1);
    QCOMPARE(items.at(0).toObject()[QStringLiteral("fileName")].toString(), QStringLiteral("plain.avi"));

    const QJsonObject pick{{QStringLiteral("hash"), md4str(metaHash)}};
    QCOMPARE(sendRequest(QByteArrayLiteral("POST"), QStringLiteral("/api/v1/search/%1/download").arg(id),
                         QJsonDocument(pick).toJson(QJsonDocument::Compact)).statusCode, 404);
}

void tst_WebServer::searchResultJson_torrentCatalogueCounts()
{
    // a catalogue torrent row as the server sends it; counts only when non-zero
    auto row = [](uint32 seeders, uint32 peers) {
        uint8 metaHash[16] = {0xED, 0x2B, 0x01, 0x10, 0xFF, 0xFF, 0x1E, 0x1B, 0x36, 0x20, 0xAD, 0xE2, 0xAF, 0x9D, 0x6E, 0x01};
        SafeMemFile mem;
        mem.write(metaHash, 16);
        mem.writeUInt32(0);
        mem.writeUInt16(0);
        mem.writeUInt32(5 + (seeders != 0) + (peers != 0));
        Tag(FT_FILENAME, QStringLiteral("catalogue.mkv")).writeNewEd2kTag(mem, UTF8Mode::Raw);
        Tag(FT_FILESIZE, uint32{700000000}).writeNewEd2kTag(mem);
        Tag(FT_META_KIND, uint32{1}).writeNewEd2kTag(mem);
        Tag(FT_META_VERSION, uint32{1}).writeNewEd2kTag(mem);
        Tag(FT_META_FILEINDEX, uint32{0xFFFFFFFF}).writeNewEd2kTag(mem);
        if (seeders != 0)
            Tag(FT_META_SEEDERS, seeders).writeNewEd2kTag(mem);
        if (peers != 0)
            Tag(FT_META_PEERS, peers).writeNewEd2kTag(mem);
        const QByteArray data = mem.takeBuffer();
        SafeMemFile in(data);
        return std::make_unique<SearchFile>(in, true);
    };

    const auto counted = row(12, 34);
    QVERIFY(counted->isMetaResult());
    const QJsonObject o = toJson(*counted);
    QCOMPARE(o[QStringLiteral("metaKind")].toString(), QStringLiteral("torrent"));
    QCOMPARE(o[QStringLiteral("metaSeeders")].toInteger(), 12);
    QCOMPARE(o[QStringLiteral("metaPeers")].toInteger(), 34);
    QVERIFY(o.contains(QStringLiteral("sourceCount")));   // kept for old clients

    // unknown (or 0: the wire can't tell) is left out
    const QJsonObject none = toJson(*row(0, 0));
    QVERIFY(!none.contains(QStringLiteral("metaSeeders")));
    QVERIFY(!none.contains(QStringLiteral("metaPeers")));

    // a plain eD2K row never carries them
    SearchFile plain;
    uint8 hash[16]{};
    hash[0] = 0x42;
    plain.setFileHash(hash);
    const QJsonObject p = toJson(plain);
    QVERIFY(!p.contains(QStringLiteral("metaSeeders")));
    QVERIFY(!p.contains(QStringLiteral("metaPeers")));
}

void tst_WebServer::deleteSearch_removesResults()
{
    SearchParams params;
    params.type = SearchType::Ed2kServer;
    const uint32 id = m_searchList->newSearch({}, params);

    const QString path = QStringLiteral("/api/v1/search/%1").arg(id);
    QCOMPARE(sendRequest(QByteArrayLiteral("DELETE"), path).statusCode, 200);
    QVERIFY(!m_searchList->hasSearch(id));
    QCOMPARE(sendRequest(QByteArrayLiteral("DELETE"), path).statusCode, 404);
}

// ---------------------------------------------------------------------------
// CORS tests
// ---------------------------------------------------------------------------

void tst_WebServer::corsOptionsRequest()
{
    auto resp = sendRequest(QByteArrayLiteral("OPTIONS"),
                            QStringLiteral("/api/v1/stats"), {}, false);
    // OPTIONS should return 204 No Content
    QCOMPARE(resp.statusCode, 204);

    // No response invites another origin to read it: "*" let any page the user
    // visits read the replies to requests it made here.
    const auto hasCors = [](const Response& r) {
        for (auto it = r.headers.cbegin(); it != r.headers.cend(); ++it) {
            if (it.key().startsWith(QStringLiteral("access-control-"), Qt::CaseInsensitive))
                return true;
        }
        return false;
    };
    QVERIFY(!hasCors(resp));
    QVERIFY(!hasCors(sendRequest(QByteArrayLiteral("GET"), QStringLiteral("/api/v1/stats"))));
}

// corsAllowedOrigins: listed origins get Access-Control-* on /api/v1/*, nobody else.
void tst_WebServer::corsAllowedOriginsOptIn()
{
    const QByteArray good = QByteArrayLiteral("http://app.example:5173");
    const QString acao = QStringLiteral("access-control-allow-origin");
    const auto hasCors = [](const Response& r) {
        for (auto it = r.headers.cbegin(); it != r.headers.cend(); ++it) {
            if (it.key().startsWith(QStringLiteral("access-control-")))
                return true;
        }
        return false;
    };
    const auto ask = [this](uint16 port, const QByteArray& method, const QString& path,
                            const QByteArray& origin, bool withKey) {
        QList<std::pair<QByteArray, QByteArray>> headers;
        if (!origin.isEmpty())
            headers.append({QByteArrayLiteral("Origin"), origin});
        if (withKey)
            headers.append({QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()});
        return sendRaw(port, method, path, {}, {}, headers);
    };
    const QString stats = QStringLiteral("/api/v1/stats");

    {
        auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ true, {},
            [](WebServer&, WebServerConfig& c) {
                c.corsAllowedOrigins = {QStringLiteral("HTTP://App.Example:5173/")};
            });
        QVERIFY(server->isRunning());
        const uint16 port = server->port();

        // Listed origin: echoed on success and on the 401 alike
        Response r = ask(port, QByteArrayLiteral("GET"), stats, good, true);
        QCOMPARE(r.statusCode, 200);
        QCOMPARE(r.headers.value(acao), QString::fromLatin1(good));
        QVERIFY(r.headers.value(QStringLiteral("vary")).contains(QStringLiteral("Origin")));
        QVERIFY(!r.headers.contains(QStringLiteral("access-control-allow-credentials")));

        r = ask(port, QByteArrayLiteral("GET"), stats, good, false);
        QCOMPARE(r.statusCode, 401);
        QCOMPARE(r.headers.value(acao), QString::fromLatin1(good));

        // Preflight carries no key and gets the full set
        r = ask(port, QByteArrayLiteral("OPTIONS"), stats, good, false);
        QCOMPARE(r.statusCode, 204);
        QCOMPARE(r.headers.value(acao), QString::fromLatin1(good));
        QVERIFY(r.headers.value(QStringLiteral("access-control-allow-methods")).contains(QStringLiteral("PATCH")));
        QVERIFY(r.headers.value(QStringLiteral("access-control-allow-headers"))
                    .contains(QStringLiteral("X-Api-Key"), Qt::CaseInsensitive));
        // PUT routes, the Bearer key and MCP's own headers; /mcp takes the same origins
        QVERIFY(r.headers.value(QStringLiteral("access-control-allow-methods")).contains(QStringLiteral("PUT")));
        QVERIFY(r.headers.value(QStringLiteral("access-control-allow-headers"))
                    .contains(QStringLiteral("Authorization"), Qt::CaseInsensitive));
        r = ask(port, QByteArrayLiteral("OPTIONS"), QStringLiteral("/mcp"), good, false);
        QCOMPARE(r.statusCode, 204);
        QCOMPARE(r.headers.value(acao), QString::fromLatin1(good));
        QVERIFY(r.headers.value(QStringLiteral("access-control-allow-headers"))
                    .contains(QStringLiteral("Mcp-Method"), Qt::CaseInsensitive));
        QVERIFY(!hasCors(ask(port, QByteArrayLiteral("OPTIONS"), QStringLiteral("/mcp"),
                             QByteArrayLiteral("http://evil.test"), false)));

        // Unlisted origin, no origin, and anything outside /api/v1/: nothing
        QVERIFY(!hasCors(ask(port, QByteArrayLiteral("GET"), stats, QByteArrayLiteral("http://evil.test"), true)));
        QVERIFY(!hasCors(ask(port, QByteArrayLiteral("OPTIONS"), stats, QByteArrayLiteral("http://evil.test"), false)));
        QVERIFY(!hasCors(ask(port, QByteArrayLiteral("GET"), stats, {}, true)));
        QVERIFY(!hasCors(ask(port, QByteArrayLiteral("GET"), QStringLiteral("/"), good, false)));

        // The gzip step rebuilds the response; the CORS headers have to survive it.
        // An explicit Accept-Encoding keeps QNetworkAccessManager from inflating.
        // Replies of 256 bytes or less are not compressed, hence the long nick.
        const QString nick = m_preferences->nick();
        m_preferences->setNick(QString(400, QLatin1Char('n')));
        const auto restoreNick = qScopeGuard([&] { m_preferences->setNick(nick); });
        r = sendRaw(port, QByteArrayLiteral("GET"), QStringLiteral("/api/v1/preferences"), {}, {},
                    {{QByteArrayLiteral("Origin"), good},
                     {QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()},
                     {QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("gzip")}});
        QCOMPARE(r.statusCode, 200);
        QCOMPARE(r.headers.value(QStringLiteral("content-encoding")), QStringLiteral("gzip"));
        QCOMPARE(r.headers.value(acao), QString::fromLatin1(good));
        QVERIFY(r.headers.value(QStringLiteral("vary")).contains(QStringLiteral("Origin")));
        server->stop();
    }

    {
        auto server = startServer(/*webUiEnabled*/ false, /*restApiEnabled*/ true, {},
            [](WebServer&, WebServerConfig& c) { c.corsAllowedOrigins = {QStringLiteral("*")}; });
        QVERIFY(server->isRunning());
        const Response r = ask(server->port(), QByteArrayLiteral("GET"), stats,
                               QByteArrayLiteral("http://anyone.test"), true);
        QCOMPARE(r.statusCode, 200);
        QCOMPARE(r.headers.value(acao), QStringLiteral("*"));
        server->stop();
    }
}

// ---------------------------------------------------------------------------
// Error tests
// ---------------------------------------------------------------------------

void tst_WebServer::invalidEndpoint()
{
    auto resp = sendRequest(QByteArrayLiteral("GET"),
                            QStringLiteral("/api/v1/nonexistent"));
    // QHttpServer returns 404 for unregistered routes
    QCOMPARE(resp.statusCode, 404);
}

// ---------------------------------------------------------------------------
// Web UI / REST API independence
// ---------------------------------------------------------------------------

// The web session travels in a cookie. Tests keep writing it as "ses=<id>" in the
// path for brevity; this moves it into the Cookie header, where the server reads it.
static QNetworkRequest sessionRequest(uint16 port, QString path)
{
    static const QRegularExpression rx(QStringLiteral("([?&])ses=([^&]*)&?"));
    QByteArray cookie;
    if (const QRegularExpressionMatch m = rx.match(path); m.hasMatch()) {
        cookie = QByteArrayLiteral("emuleqt_ses_") + QByteArray::number(port) + '=' + m.captured(2).toLatin1();
        path.replace(m.capturedStart(), m.capturedLength(), m.captured(1));
        if (path.endsWith(QLatin1Char('?')) || path.endsWith(QLatin1Char('&')))
            path.chop(1);
    }
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(port).arg(path)));
    if (!cookie.isEmpty())
        req.setRawHeader(QByteArrayLiteral("Cookie"), cookie);
    return req;
}

int tst_WebServer::rawGetStatus(uint16 port, const QString& path, bool withKey)
{
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1%2").arg(port).arg(path)));
    if (withKey)
        req.setRawHeader(QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8());

    QNetworkReply* reply = m_nam.get(req);
    if (!reply->isFinished()) {
        QEventLoop loop;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(5000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    reply->deleteLater();
    return code;
}

QString tst_WebServer::rawGetBody(uint16 port, const QString& path)
{
    QNetworkRequest req = sessionRequest(port, path);
    QNetworkReply* reply = m_nam.get(req);
    if (!reply->isFinished()) {
        QEventLoop loop;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(5000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    const QString body = QString::fromUtf8(reply->readAll());
    reply->deleteLater();
    return body;
}

std::unique_ptr<WebServer> tst_WebServer::startServer(
    bool webUiEnabled, bool restApiEnabled, const QString& templatePath,
    const std::function<void(WebServer&, WebServerConfig&)>& tweak)
{
    auto server = std::make_unique<WebServer>();
    server->setStatistics(m_stats.get());
    server->setFriendList(m_friendList.get());
    server->setServerList(m_serverList.get());
    server->setServerConnect(m_serverConnect.get());
    server->setDownloadQueue(m_downloadQueue.get());
    server->setUploadQueue(m_uploadQueue.get());
    server->setSharedFileList(m_sharedFiles.get());
    server->setSearchList(m_searchList.get());
    server->setPreferences(m_preferences.get());
    server->setBundleDir(QString());   // a test that wants one sets it in tweak

    WebServerConfig config;
    config.enabled = true;
    config.webUiEnabled = webUiEnabled;
    config.restApiEnabled = restApiEnabled;
    config.port = 0;
    config.listenAddress = QStringLiteral("127.0.0.1");  // see initTestCase
    config.apiKey = m_apiKey;
    config.templatePath = templatePath;  // empty by default — page render is not under test here
    config.rateLimitPerSecond = 0;       // see initTestCase
    if (tweak)
        tweak(*server, config);

    server->start(config);
    return server;
}

void tst_WebServer::arr_qbitLoginAndTorznab()
{
    // off: neither surface is routed
    auto off = startServer(false, false);
    QCOMPARE(sendRaw(off->port(), "GET", QStringLiteral("/api/v2/app/webapiVersion")).statusCode, 404);
    off->stop();

    auto server = startServer(false, false, {}, [](WebServer&, WebServerConfig& config) {
        config.arrApiEnabled = true;
        config.arrSearchWaitSeconds = 5;
    });
    const uint16 port = server->port();
    const QByteArray form = "application/x-www-form-urlencoded";

    // no session: 403, as qBittorrent answers
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v2/app/webapiVersion")).statusCode, 403);
    const auto wrong = sendRaw(port, "POST", QStringLiteral("/api/v2/auth/login"), "username=x&password=nope", form);
    QCOMPARE(wrong.rawBody, QByteArray("Fails."));

    const auto login = sendRaw(port, "POST", QStringLiteral("/api/v2/auth/login"),
                               "username=sonarr&password=" + QUrl::toPercentEncoding(m_apiKey), form);
    QCOMPARE(login.rawBody, QByteArray("Ok."));
    QString cookie;
    for (auto it = login.headers.cbegin(); it != login.headers.cend(); ++it) {
        if (it.key().compare(QLatin1StringView("set-cookie"), Qt::CaseInsensitive) == 0)
            cookie = it.value().section(u';', 0, 0);
    }
    QVERIFY2(cookie.startsWith(QLatin1StringView("SID=")), qPrintable(cookie));
    const QList<std::pair<QByteArray, QByteArray>> session{{"Cookie", cookie.toUtf8()}};

    const auto version = sendRaw(port, "GET", QStringLiteral("/api/v2/app/webapiVersion"), {}, {}, session);
    QCOMPARE(version.statusCode, 200);
    QVERIFY(version.rawBody.startsWith("2."));
    const auto info = sendRaw(port, "GET", QStringLiteral("/api/v2/torrents/info?category=tv-sonarr"), {}, {}, session);
    QCOMPARE(info.statusCode, 200);
    QVERIFY(QJsonDocument::fromJson(info.rawBody).isArray());
    const auto prefs = sendRaw(port, "GET", QStringLiteral("/api/v2/app/preferences"), {}, {}, session);
    // the BitTorrent seed limits stand for a torrent's "global" (-2) limits
    QCOMPARE(QJsonDocument::fromJson(prefs.rawBody).object().value(QLatin1StringView("max_ratio_enabled")).toBool(),
             m_preferences->btSeedRatioPercent() > 0);
    // a real torrent while BitTorrent is not there
    const auto add = sendRaw(port, "POST", QStringLiteral("/api/v2/torrents/add"),
                             "urls=" + QUrl::toPercentEncoding(QStringLiteral("magnet:?xt=urn:btih:%1&xl=5")
                                                                   .arg(QString(40, u'a'))), form, session);
    QCOMPARE(add.rawBody, QByteArray("Fails."));
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v2/torrents/properties?hash=%1").arg(QString(40, u'0')),
                     {}, {}, session).statusCode, 404);
    // a season pack's .torrent is over the anonymous body cap: the login lifts it
    const QByteArray large = "urls=" + QByteArray(100 * 1024, 'x');
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/api/v2/torrents/add"), large, form).statusCode, 413);
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/api/v2/torrents/add"), large, form,
                     {{"Cookie", "SID=nope"}}).statusCode, 413);
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/api/v2/torrents/add"), large, form, session).statusCode, 200);
    // the API key works without a login
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v2/app/version"), {}, {},
                     {{"X-Api-Key", m_apiKey.toUtf8()}}).statusCode, 200);

    // Torznab: the key in the query
    const auto refused = sendRaw(port, "GET", QStringLiteral("/torznab/api?t=caps&apikey=wrong"));
    QVERIFY(refused.rawBody.contains("code=\"100\""));
    const auto caps = sendRaw(port, "GET", QStringLiteral("/torznab/api?t=caps&apikey=%1").arg(m_apiKey));
    QVERIFY(caps.rawBody.contains("<tv-search"));
    // no query: the feed; empty here, so one placeholder row (Sonarr's test needs a row)
    const auto feed = sendRaw(port, "GET", QStringLiteral("/torznab/api?t=tvsearch&cat=5030&apikey=%1").arg(m_apiKey));
    QCOMPARE(feed.statusCode, 200);
    QCOMPARE(feed.rawBody.count("<item>"), 1);
    QVERIFY(feed.rawBody.contains("value=\"5030\""));
    server->stop();
}

#ifdef EMULE_HAVE_BITTORRENT
void tst_WebServer::arr_qbitRealTorrents()
{
    // Arr's category (the fake ApiBackend creates none in the preferences)
    const QList<DownloadCategory> categoriesBefore = m_preferences->categories();
    const auto restore = qScopeGuard([&] { m_preferences->setCategories(categoriesBefore); });
    QList<DownloadCategory> categories = categoriesBefore;
    if (categories.isEmpty())
        categories.append(DownloadCategory{});
    DownloadCategory tv;
    tv.title = QStringLiteral("tv-sonarr");
    categories.append(tv);
    m_preferences->setCategories(categories);
    const int sonarr = int(categories.size()) - 1;

    FakeTorrentBackend fake;
    auto server = startServer(false, false, {}, [&fake](WebServer& s, WebServerConfig& config) {
        config.arrApiEnabled = true;
        s.setTorrentBackend(&fake);
    });
    const uint16 port = server->port();
    const QByteArray form = "application/x-www-form-urlencoded";
    const QList<std::pair<QByteArray, QByteArray>> key{{"X-Api-Key", m_apiKey.toUtf8()}};
    const QString hashA(40, u'a');
    const QString hashB(40, u'b');
    const auto rowsOf = [&](const QString& query) {
        const auto r = sendRaw(port, "GET", QStringLiteral("/api/v2/torrents/info") + query, {}, {}, key);
        return QJsonDocument::fromJson(r.rawBody).array();
    };
    const auto post = [&](const QString& path, const QByteArray& body) {
        return sendRaw(port, "POST", QStringLiteral("/api/v2/torrents/") + path, body, form, key);
    };

    // both torrents listed with their own hashes; A downloads, B seeds
    QJsonArray rows = rowsOf({});
    QJsonObject a;
    QJsonObject b;
    for (const QJsonValue& v : rows) {
        const QJsonObject o = v.toObject();
        if (o.value(QLatin1StringView("hash")).toString() == hashA)
            a = o;
        if (o.value(QLatin1StringView("hash")).toString() == hashB)
            b = o;
    }
    QVERIFY2(!a.isEmpty() && !b.isEmpty(), QJsonDocument(rows).toJson());
    QCOMPARE(a.value(QLatin1StringView("state")).toString(), QStringLiteral("downloading"));
    QCOMPARE(a.value(QLatin1StringView("progress")).toDouble(), 0.4);
    QCOMPARE(b.value(QLatin1StringView("state")).toString(), QStringLiteral("stalledUP"));
    QCOMPARE(b.value(QLatin1StringView("ratio")).toDouble(), 2.0);
    QCOMPARE(b.value(QLatin1StringView("ratio_limit")).toDouble(), -2.0);   // global
    QCOMPARE(b.value(QLatin1StringView("content_path")).toString(), QDir::toNativeSeparators(QStringLiteral("/dl/Beta")));
    QCOMPARE(rowsOf(QStringLiteral("?filter=completed")).size(), 1);
    QCOMPARE(rowsOf(QStringLiteral("?hashes=") + hashA).size(), 1);

    // a magnet in Arr's category: created, then given to the engine with the save path
    fake.nextAdd = {TorrentWebAddOutcome::Added, FakeTorrentBackend::idA(), {}};
    const QString magnet = QStringLiteral("magnet:?xt=urn:btih:%1&dn=Show.S01E01").arg(QString(40, u'c'));
    QCOMPARE(post(QStringLiteral("add"), "category=tv-sonarr&savepath=%2Fmedia&urls=" + QUrl::toPercentEncoding(magnet))
                 .rawBody, QByteArray("Ok."));
    QCOMPARE(fake.lastMagnet, magnet);
    QCOMPARE(fake.lastSavePath, QStringLiteral("/media"));
    QCOMPARE(fake.lastCategory, sonarr);

    // a .torrent upload, already there in another category: moved to Arr's
    const QByteArray torrent = QByteArrayLiteral("d4:infod4:name1:xee");
    const QByteArray boundary = "----arr";
    fake.nextAdd = {TorrentWebAddOutcome::Duplicate, FakeTorrentBackend::idB(), {}};
    const auto upload = sendRaw(port, "POST", QStringLiteral("/api/v2/torrents/add"),
                                multipartBody(boundary, {{"category", "tv-sonarr"}}, {{"torrents", "x.torrent", torrent}}),
                                "multipart/form-data; boundary=" + boundary, key);
    QCOMPARE(upload.rawBody, QByteArray("Ok."));
    QCOMPARE(fake.lastFile, torrent);
    QCOMPARE(fake.categories.value(FakeTorrentBackend::idB()), sonarr);
    QCOMPARE(rowsOf(QStringLiteral("?category=tv-sonarr")).size(), 1);

    // names match exactly, as in qBittorrent: ours in another case is not Arr's category
    QCOMPARE(rowsOf(QStringLiteral("?category=TV-Sonarr")).size(), 0);
    QCOMPARE(post(QStringLiteral("createCategory"), "category=tv-sonarr").statusCode, 409);
    // no category to be had (the fake creates none): refused, not filed under none
    fake.lastMagnet.clear();
    QCOMPARE(post(QStringLiteral("add"), "category=TV-Sonarr&urls=" + QUrl::toPercentEncoding(magnet)).statusCode, 409);
    QVERIFY(fake.lastMagnet.isEmpty());

    // engine refuses: Fails.
    fake.nextAdd = {TorrentWebAddOutcome::Invalid, {}, QStringLiteral("bad")};
    QCOMPARE(post(QStringLiteral("add"), "urls=" + QUrl::toPercentEncoding(magnet)).rawBody, QByteArray("Fails."));

    // actions reach the engine by hash
    fake.calls.clear();
    post(QStringLiteral("pause"), "hashes=" + hashA.toUtf8());
    post(QStringLiteral("resume"), "hashes=" + hashA.toUtf8());
    post(QStringLiteral("setCategory"), "category=&hashes=" + hashB.toUtf8());
    post(QStringLiteral("delete"), "deleteFiles=true&hashes=" + hashB.toUtf8());
    QCOMPARE(fake.calls, (QStringList{QStringLiteral("pause:") + FakeTorrentBackend::idA(),
                                      QStringLiteral("resume:") + FakeTorrentBackend::idA(),
                                      QStringLiteral("category:%1:0").arg(FakeTorrentBackend::idB()),
                                      QStringLiteral("remove:%1:true").arg(FakeTorrentBackend::idB())}));

    // seed limits: ratio 1.5, no time limit
    post(QStringLiteral("setShareLimits"), "ratioLimit=1.5&seedingTimeLimit=-1&hashes=" + hashB.toUtf8());
    QCOMPARE(fake.optionMap.value(QStringLiteral("ratioMode")).toInteger(), 2);
    QCOMPARE(fake.optionMap.value(QStringLiteral("ratioPercent")).toInteger(), 150);
    QCOMPARE(fake.optionMap.value(QStringLiteral("seedTimeMode")).toInteger(), 1);
    const auto props = sendRaw(port, "GET", QStringLiteral("/api/v2/torrents/properties?hash=") + hashB, {}, {}, key);
    QCOMPARE(QJsonDocument::fromJson(props.rawBody).object().value(QLatin1StringView("name")).toString(),
             QStringLiteral("Beta"));
    const auto files = sendRaw(port, "GET", QStringLiteral("/api/v2/torrents/files?hash=") + hashA, {}, {}, key);
    QCOMPARE(QJsonDocument::fromJson(files.rawBody).array().size(), 3);

    // BitTorrent off: no rows, adds fail
    fake.isRunning = false;
    QVERIFY(rowsOf({}).isEmpty());
    QCOMPARE(post(QStringLiteral("add"), "urls=" + QUrl::toPercentEncoding(magnet)).rawBody, QByteArray("Fails."));
    server->stop();
}
#endif

void tst_WebServer::rest_emptyApiKeyLetsNobodyIn()
{
    auto server = startServer(false, true, {}, [](WebServer&, WebServerConfig& config) {
        config.apiKey.clear();
    });
    QCOMPARE(rawGetStatus(server->port(), QStringLiteral("/api/v1/stats"), false), 401);
    QCOMPARE(rawGetStatus(server->port(), QStringLiteral("/api/v1/stats"), true), 401);
    server->stop();

    // And the preferences never hold an empty one
    Preferences prefs;
    prefs.setWebServerApiKey(QString());
    QVERIFY(prefs.webServerApiKey().size() >= 32);
}

void tst_WebServer::rest_patchPreferencesIsAllOrNothing()
{
    const QString nick = m_preferences->nick();
    const uint32 up = m_preferences->maxUpload();
    const auto patch = [&](const char* json) {
        return sendRequest(QByteArrayLiteral("PATCH"), QStringLiteral("/api/v1/preferences"),
                           QByteArray(json)).statusCode;
    };

    // A good field next to a bad one changes neither
    QCOMPARE(patch(R"({"nick":"changed","maxUpload":-5})"), 400);
    QCOMPARE(patch(R"({"nick":"changed","maxUpload":1.5})"), 400);
    QCOMPARE(patch(R"({"nick":"changed","maxUpload":"12"})"), 400);
    QCOMPARE(patch(R"({"nick":"changed","webServerPort":4711})"), 400);   // read-only
    QCOMPARE(patch(R"({"nick":"changed","port":0})"), 400);
    QCOMPARE(patch(R"({"nick":"changed","noSuchKey":true})"), 400);
    QCOMPARE(patch(R"({"nick":""})"), 400);
    QCOMPARE(patch(R"({"autoConnect":1})"), 400);
    QCOMPARE(m_preferences->nick(), nick);
    QCOMPARE(m_preferences->maxUpload(), up);

    QCOMPARE(patch(R"({"maxUpload":77})"), 200);
    QCOMPARE(m_preferences->maxUpload(), uint32{77});
    m_preferences->setMaxUpload(up);
}

void tst_WebServer::rest_patchReportsRatioCappedDownload()
{
    const uint32 up = m_preferences->maxUpload();
    const uint32 down = m_preferences->maxDownload();
    const auto restore = qScopeGuard([&] {
        m_preferences->setMaxUpload(up);
        m_preferences->setMaxDownload(down);
    });
    const auto limit = [&](const char* json) {
        const auto r = sendRequest(QByteArrayLiteral("PATCH"), QStringLiteral("/api/v1/preferences"),
                                   QByteArray(json));
        return r.json.object().value(QStringLiteral("downloadLimit")).toObject();
    };

    // 9 KB/s up: 4x
    QJsonObject o = limit(R"({"maxUpload":9,"maxDownload":500})");
    QCOMPARE(o.value(QStringLiteral("configuredKb")).toInt(), 500);
    QCOMPARE(o.value(QStringLiteral("effectiveKb")).toInt(), 36);
    QVERIFY(o.value(QStringLiteral("ratioCapped")).toBool());
    QVERIFY(o.value(QStringLiteral("hint")).toString().contains(QStringLiteral("4x")));

    // Unlimited down is capped all the same; 13 KB/s up: 5x
    o = limit(R"({"maxUpload":13,"maxDownload":0})");
    QCOMPARE(o.value(QStringLiteral("effectiveKb")).toInt(), 65);
    QVERIFY(o.value(QStringLiteral("ratioCapped")).toBool());

    // Below the cap: no hint
    o = limit(R"({"maxUpload":12,"maxDownload":40})");
    QCOMPARE(o.value(QStringLiteral("effectiveKb")).toInt(), 40);
    QVERIFY(!o.value(QStringLiteral("ratioCapped")).toBool());
    QVERIFY(!o.contains(QStringLiteral("hint")));
    o = limit(R"({"maxUpload":100,"maxDownload":500})");
    QCOMPARE(o.value(QStringLiteral("effectiveKb")).toInt(), 500);
    QVERIFY(!o.contains(QStringLiteral("hint")));
    // No free tier (MFC frees 20 KB/s): 10x
    o = limit(R"({"maxUpload":20,"maxDownload":500})");
    QCOMPARE(o.value(QStringLiteral("effectiveKb")).toInt(), 200);
    QVERIFY(o.value(QStringLiteral("ratioCapped")).toBool());
}

void tst_WebServer::rest_patchPortsReportsListenPorts()
{
    const uint16 tcp = m_preferences->port();
    const uint16 udp = m_preferences->udpPort();
    const auto restore = qScopeGuard([&] {
        m_preferences->setPort(tcp);
        m_preferences->setUdpPort(udp);
        m_apiBackend.nextPrefReport = {};
    });

    m_apiBackend.nextPrefReport.ports = PortApplyResult::RestartRequired;
    m_apiBackend.nextPrefReport.tcpPort = tcp;
    m_apiBackend.nextPrefReport.udpPort = udp;
    const auto r = sendRequest(QByteArrayLiteral("PATCH"), QStringLiteral("/api/v1/preferences"),
                               QByteArrayLiteral(R"({"port":12346,"udpPort":12345})"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(m_preferences->port(), uint16{12346});
    QCOMPARE(m_preferences->udpPort(), uint16{12345});

    const QJsonObject body = r.json.object();
    QCOMPARE(body.value(QStringLiteral("port")).toInt(), 12346);
    const QJsonObject ports = body.value(QStringLiteral("listenPorts")).toObject();
    QCOMPARE(ports.value(QStringLiteral("result")).toString(), QStringLiteral("restartRequired"));
    QCOMPARE(ports.value(QStringLiteral("tcpPort")).toInt(), int(tcp));
    QCOMPARE(ports.value(QStringLiteral("udpPort")).toInt(), int(udp));

    // Nothing about ports: still answered, as unchanged
    m_apiBackend.nextPrefReport = {};
    const auto plain = sendRequest(QByteArrayLiteral("PATCH"), QStringLiteral("/api/v1/preferences"),
                                   QByteArrayLiteral(R"({"autoConnect":false})"));
    QCOMPARE(plain.statusCode, 200);
    QCOMPARE(plain.json.object().value(QStringLiteral("listenPorts"))
                 .toObject().value(QStringLiteral("result")).toString(),
             QStringLiteral("unchanged"));
    QCOMPARE(plain.json.object().value(QStringLiteral("network"))
                 .toObject().value(QStringLiteral("result")).toString(),
             QStringLiteral("unchanged"));

    // A bind change reconnects live: no restart
    const QString bind = m_preferences->bindAddress();
    const auto restoreBind = qScopeGuard([&] { m_preferences->setBindAddress(bind); });
    m_apiBackend.nextPrefReport.network = BindApplyResult::Reopened;
    const auto rebound = sendRequest(QByteArrayLiteral("PATCH"),
                                     QStringLiteral("/api/v1/preferences"),
                                     QByteArrayLiteral(R"({"bindAddress":"lo0"})"));
    QCOMPARE(rebound.statusCode, 200);
    QCOMPARE(rebound.json.object().value(QStringLiteral("network"))
                 .toObject().value(QStringLiteral("result")).toString(),
             QStringLiteral("reopened"));
}

void tst_WebServer::rest_unknownSearchResultsIs404()
{
    QCOMPARE(sendRequest(QByteArrayLiteral("GET"),
                         QStringLiteral("/api/v1/search/987654/results")).statusCode, 404);
}

void tst_WebServer::log_masksTokensAndSecretHeaders()
{
    const QString logged = WebServer::redactedUrl(
        QUrl(QStringLiteral("http://h:1/stream/AB?token=s3cret&x=1")));
    QVERIFY(!logged.contains(QStringLiteral("s3cret")));
    QVERIFY(logged.contains(QStringLiteral("x=1")));
    QCOMPARE(WebServer::redactedUrl(QUrl(QStringLiteral("http://h:1/a?x=1"))),
             QStringLiteral("http://h:1/a?x=1"));
    QVERIFY(WebServer::isSecretHeader(u"Cookie"));
    QVERIFY(WebServer::isSecretHeader(u"X-Api-Key"));
    QVERIFY(WebServer::isSecretHeader(u"authorization"));
    QVERIFY(!WebServer::isSecretHeader(u"Range"));
}

// HTTPS asked for and not possible: no plaintext stand-in for either surface.
void tst_WebServer::https_withoutAUsableCertificateServesNothing()
{
    auto server = startServer(true, true, {}, [](WebServer&, WebServerConfig& config) {
        config.httpsEnabled = true;
        config.certPath = QStringLiteral("/nonexistent/cert.pem");
        config.keyPath = QStringLiteral("/nonexistent/key.pem");
    });
    // Still up, for the preview stream
    QVERIFY(server->isRunning());
    QVERIFY(!server->isHttps());
    const uint16 port = server->port();
    QCOMPARE(rawGetStatus(port, QStringLiteral("/api/v1/stats"), true), 404);
    QCOMPARE(rawGetStatus(port, QStringLiteral("/"), false), 404);
    // What was asked for is unchanged, so an unrelated preference save restarts nothing
    QVERIFY(server->config().httpsEnabled);
    server->stop();
}

void tst_WebServer::https_servesRsaAndEcKeys_data()
{
    QTest::addColumn<QStringList>("keyArgs");
    QTest::newRow("rsa") << QStringList{QStringLiteral("rsa:2048")};
    QTest::newRow("ec") << QStringList{QStringLiteral("ec"), QStringLiteral("-pkeyopt"),
                                       QStringLiteral("ec_paramgen_curve:prime256v1")};
}

void tst_WebServer::https_servesRsaAndEcKeys()
{
    QFETCH(QStringList, keyArgs);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString cert = dir.filePath(QStringLiteral("cert.pem"));
    const QString key = dir.filePath(QStringLiteral("key.pem"));

    QProcess openssl;
    openssl.start(QStringLiteral("openssl"),
                  QStringList{QStringLiteral("req"), QStringLiteral("-x509"), QStringLiteral("-newkey")}
                      + keyArgs
                      + QStringList{QStringLiteral("-nodes"), QStringLiteral("-keyout"), key,
                                    QStringLiteral("-out"), cert, QStringLiteral("-days"),
                                    QStringLiteral("2"), QStringLiteral("-subj"),
                                    QStringLiteral("/CN=localhost")});
    if (!openssl.waitForFinished(20000) || openssl.exitCode() != 0 || !QFile::exists(cert))
        QSKIP("openssl is not available");

    auto server = startServer(false, true, {}, [&](WebServer&, WebServerConfig& config) {
        config.httpsEnabled = true;
        config.certPath = cert;
        config.keyPath = key;
    });
    QVERIFY(server->isRunning());
    // SecureTransport can't serve EC: refused up front, not a silent handshake failure
    if (QTest::currentDataTag() == QByteArrayLiteral("ec")
        && QSslSocket::activeBackend() == QStringLiteral("securetransport")) {
        QVERIFY(!server->isHttps());
        server->stop();
        return;
    }
    QVERIFY(server->isHttps());

    QNetworkRequest req(QUrl(QStringLiteral("https://127.0.0.1:%1/api/v1/stats").arg(server->port())));
    req.setRawHeader(QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8());
    QNetworkAccessManager nam;
    QNetworkReply* reply = nam.get(req);
    QObject::connect(reply, &QNetworkReply::sslErrors, reply,
                     [reply](const QList<QSslError>&) { reply->ignoreSslErrors(); });
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    loop.exec();
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 200);
    reply->deleteLater();
    server->stop();
}

// A preference save restarts the server only when its own settings changed.
void tst_WebServer::configFromPreferences_differsOnlyOnWhatTheServerUses()
{
    Preferences prefs;
    prefs.setWebServerEnabled(true);
    const WebServerConfig before = WebServerConfig::fromPreferences(prefs);

    prefs.setNick(QStringLiteral("someone else"));
    prefs.setMaxUpload(prefs.maxUpload() + 7);
    QVERIFY(WebServerConfig::fromPreferences(prefs) == before);

    prefs.setWebServerPort(static_cast<uint16>(before.port + 1));
    QVERIFY(!(WebServerConfig::fromPreferences(prefs) == before));
    prefs.setWebServerPort(before.port);
    prefs.setWebServerAdminPassword(QStringLiteral("0123456789abcdef"));
    QVERIFY(!(WebServerConfig::fromPreferences(prefs) == before));

    // Every setting the server takes reaches it
    prefs.setWebServerCorsAllowedOrigins({QStringLiteral("http://app.example")});
    QCOMPARE(WebServerConfig::fromPreferences(prefs).corsAllowedOrigins,
             QStringList{QStringLiteral("http://app.example")});
}

// REST enabled, web UI disabled: /api/v1/* is served, the UI 404s.
void tst_WebServer::restApiWithoutWebUi()
{
    auto server = startServer(/*webUiEnabled*/ false, /*restApiEnabled*/ true);
    QVERIFY(server->isRunning());
    const uint16 port = server->port();
    QVERIFY(port > 0);

    QCOMPARE(rawGetStatus(port, QStringLiteral("/api/v1/stats"), /*withKey*/ true), 200);
    QCOMPARE(rawGetStatus(port, QStringLiteral("/api/v1/stats"), /*withKey*/ false), 401);
    QCOMPARE(rawGetStatus(port, QStringLiteral("/"), /*withKey*/ false), 404);

    server->stop();
}

// Web UI enabled, REST disabled: the UI root is served, /api/v1/* 404s.
void tst_WebServer::webUiWithoutRestApi()
{
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false);
    QVERIFY(server->isRunning());
    const uint16 port = server->port();
    QVERIFY(port > 0);

    // The UI root is registered (renders the login page even without a template).
    QVERIFY(rawGetStatus(port, QStringLiteral("/"), /*withKey*/ false) != 404);
    // REST is not registered — even with a valid key it 404s.
    QCOMPARE(rawGetStatus(port, QStringLiteral("/api/v1/stats"), /*withKey*/ true), 404);

    server->stop();
}

// ---------------------------------------------------------------------------
// Preview streaming
//
// The one route registered whether or not the web UI and the REST API are on,
// because the GUI's Preview action rides on it. It has its own gate — a
// per-process random token — so none of these send an API key.
// ---------------------------------------------------------------------------

namespace {

/// A file of @p size bytes whose content encodes its own offset, so a wrong
/// seek shows up as wrong *bytes* and not merely as a wrong length.
/// @p body holds writePattern's bytes from file offset @p from
bool isPattern(const QByteArray& body, qint64 from)
{
    for (qsizetype i = 0; i < body.size(); ++i) {
        if (quint8(body.at(i)) != quint8((from + i) & 0xFF))
            return false;
    }
    return true;
}

QString writePattern(QTemporaryDir& dir, const QString& name, qint64 size)
{
    const QString path = dir.filePath(name);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return {};

    QByteArray block(64 * 1024, Qt::Uninitialized);
    qint64 written = 0;
    while (written < size) {
        for (qsizetype i = 0; i < block.size(); ++i)
            block[i] = char((written + i) & 0xFF);
        const qint64 chunk = qMin<qint64>(block.size(), size - written);
        f.write(block.constData(), chunk);
        written += chunk;
    }
    f.close();
    return path;
}

} // namespace

void tst_WebServer::previewRejectsAMissingOrWrongStreamToken()
{
    m_webServer->setUsenetStreamResolver([](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{QStringLiteral("/nonexistent"), 0, 0, 0}};
        return src;
    });

    // No token at all.
    QCOMPARE(sendRanged(QStringLiteral("/api/v1/usenet/some-id/0/preview"), {}).statusCode, 401);

    // A wrong one — also what an old GUI sends after the daemon restarts and
    // mints a new token, so it has to be a clean 401 that gives nothing away.
    const auto wrong = sendRanged(
        QStringLiteral("/api/v1/usenet/some-id/0/preview?token=not-the-token"), {});
    QCOMPARE(wrong.statusCode, 401);
    QVERIFY(!wrong.rawBody.contains(m_webServer->streamToken().toUtf8()));

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewRejectsABadFileIndex()
{
    bool resolverCalled = false;
    m_webServer->setUsenetStreamResolver([&resolverCalled](const UsenetStreamRequest&) {
        resolverCalled = true;
        return UsenetStreamSource{};
    });

    const QString token = m_webServer->streamToken();
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/some-id/notanumber/preview?token=%1").arg(token), {});

    QCOMPARE(resp.statusCode, 400);
    // Rejected before the queue is touched: a malformed URL is not a lookup.
    QVERIFY(!resolverCalled);

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewCarriesTheArchiveEntryFromTheQuery()
{
    int seenEntry = -99;
    m_webServer->setUsenetStreamResolver([&seenEntry](const UsenetStreamRequest& ask) {
        seenEntry = ask.entryOrdinal;
        return UsenetStreamSource{};
    });

    const QString token = m_webServer->streamToken();

    (void)sendRanged(QStringLiteral("/api/v1/usenet/some-id/0/preview?token=%1&entry=2")
                         .arg(token), {});
    QCOMPARE(seenEntry, 2);

    // No `entry=` means the first playable file, which is what every URL
    // predating the chooser carries — the back-compat guarantee, asserted.
    seenEntry = -99;
    (void)sendRanged(QStringLiteral("/api/v1/usenet/some-id/0/preview?token=%1").arg(token), {});
    QCOMPARE(seenEntry, -1);

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewRejectsABadArchiveEntry()
{
    bool resolverCalled = false;
    m_webServer->setUsenetStreamResolver([&resolverCalled](const UsenetStreamRequest&) {
        resolverCalled = true;
        return UsenetStreamSource{};
    });

    const QString token = m_webServer->streamToken();

    for (const QString& bad : {QStringLiteral("abc"), QStringLiteral("-3")}) {
        const auto resp = sendRanged(
            QStringLiteral("/api/v1/usenet/some-id/0/preview?token=%1&entry=%2")
                .arg(token, bad), {});
        QCOMPARE(resp.statusCode, 400);
        // Same rule as a bad file index: a malformed URL is not a lookup.
        QVERIFY2(!resolverCalled, qPrintable(bad));
    }

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewWithoutATotalMustNotAnswerTheOpeningRequestWith200()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // What a still-extracting release looks like early on: a small prefix of a
    // large file, and a caller that did not say how large.
    constexpr qint64 kSoFar = 64 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSoFar);
    QVERIFY(!path.isEmpty());

    m_webServer->setUsenetStreamResolver([path](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSoFar}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = 0;            // "I do not know" — the trap
        src.availableEnd = kSoFar;
        return src;
    });

    const QString token = m_webServer->streamToken();
    const QString url = QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token);

    // A player opens with no Range header at all. With no total the route can
    // only take the file's current length for the whole thing, and then
    // `data.size() == fileSize` makes the answer a **200 OK** carrying "the
    // complete movie, 64 KiB long". The client latches that and never asks for
    // more. Whoever supplies these pieces must therefore always supply a real
    // total — see UsenetQueue::streamFromExtraction, which waits rather than
    // answer without one.
    const auto resp = sendRanged(url, {});
    QVERIFY2(resp.statusCode != 200,
             "a growing file with no declared total was served as a complete one");
    QCOMPARE(resp.statusCode, 206);

    // RFC 9110 §14.4: `*` is how a complete length that is not yet known is
    // written. Any number here would be the wrong one.
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 0-%1/*").arg(kSoFar - 1));

    m_webServer->setUsenetStreamResolver({});
}

// A responder must not outlive the server: stop() while a preview waits for its bytes, and
// while the pool reads its window. Before: use after free in ~QHttpServerResponder.
void tst_WebServer::stopDropsPreviewsStillPending()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), 64 * 1024);
    QVERIFY(!path.isEmpty());

    for (const bool waiting : {true, false}) {
        auto server = startServer(false, true);
        int calls = 0;
        server->setUsenetStreamResolver([&](const UsenetStreamRequest&) {
            UsenetStreamSource src;
            src.found = true;
            src.pieces = {{path, 0, 0, 64 * 1024}};
            src.fileName = QStringLiteral("movie.mkv");
            src.totalSize = waiting ? 128 * 1024 : 0;       // 0: one window, read on the pool
            src.availableEnd = waiting ? 0 : 64 * 1024;
            if (++calls == 1)
                QTimer::singleShot(0, server.get(), [&] { server->stop(); });
            return src;
        });
        QTcpSocket client;
        client.connectToHost(QHostAddress::LocalHost, server->port());
        QVERIFY(client.waitForConnected(3000));
        client.write("GET /api/v1/usenet/item/0/preview?token=" + server->streamToken().toUtf8()
                     + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        QTRY_VERIFY_WITH_TIMEOUT(calls > 0 && !server->isRunning(), 5000);
        const int atStop = calls;
        QThreadPool::globalInstance()->waitForDone();
        QTest::qWait(1000);     // a poll left over would ask again, a late answer would crash
        QCOMPARE(calls, atStop);
    }
}

void tst_WebServer::previewStreamsTheWholeRange()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    constexpr qint64 kSize = 6 * 1024 * 1024;   // over the old 4 MiB cap
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    m_webServer->setUsenetStreamResolver([path](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = kSize;
        src.complete = true;
        return src;
    });

    const QString token = m_webServer->streamToken();
    const QString url = QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token);

    // `bytes=0-` is what a player opens with: the whole file, streamed off disk
    // rather than assembled in memory
    const auto resp = sendRanged(url, QByteArrayLiteral("bytes=0-"));
    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(qint64(resp.rawBody.size()), kSize);
    QVERIFY(isPattern(resp.rawBody, 0));
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 0-%1/%2").arg(kSize - 1).arg(kSize));
    QCOMPARE(resp.headers.value(QStringLiteral("accept-ranges")), QStringLiteral("bytes"));

    // a closed range is exactly that range, the right bytes in it
    const auto next = sendRanged(url, QByteArrayLiteral("bytes=4194304-4194403"));
    QCOMPARE(next.statusCode, 206);
    QCOMPARE(next.rawBody.size(), qsizetype(100));
    QVERIFY(isPattern(next.rawBody, 4194304));

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewWithoutARangeIsTheWholeFile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // GStreamer (Clapper, Totem) opens with no Range and takes Content-Length for
    // the file's size; a capped 206 played the first 4 MiB and stopped (#279)
    constexpr qint64 kSize = 5 * 1024 * 1024 + 123;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());
    m_webServer->setBtStreamResolver([path](const QString&, int, qint64, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.pieces = {{path, 0, 0, kSize}};
        src.availableEnd = kSize;
        return src;
    });
    QVERIFY(!m_preferences->downloadSeeking());

    const auto resp = sendRanged(
        QStringLiteral("/api/v1/torrents/bt:v1:%1/-1/preview?token=%2")
            .arg(QString(40, QLatin1Char('e')), m_webServer->streamToken()),
        {});
    m_webServer->setBtStreamResolver({});

    QCOMPARE(resp.statusCode, 200);
    QCOMPARE(resp.headers.value(QStringLiteral("content-length")), QString::number(kSize));
    QVERIFY(!resp.headers.contains(QStringLiteral("content-range")));
    QCOMPARE(qint64(resp.rawBody.size()), kSize);
    QVERIFY(isPattern(resp.rawBody, 0));
}
void tst_WebServer::previewStreamWaitsAtTheWriteHead()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // The file is already its final length on disk — ArticleWriter::reserve()
    // preallocates it — so its size says nothing about how much has arrived. The
    // stream hands out what has, waits at the write head and goes on as more lands.
    constexpr qint64 kSize = 1024 * 1024;
    constexpr qint64 kHave = 300 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    QElapsedTimer since;
    since.start();
    QList<qint64> offsets;
    bool fetchedAlways = true;
    m_webServer->setUsenetStreamResolver([&](const UsenetStreamRequest& ask) {
        fetchedAlways = fetchedAlways && ask.fetch;
        offsets << ask.wantOffset;
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = since.elapsed() > 600 ? kSize : kHave;
        return src;
    });
    m_preferences->setDownloadSeeking(true);

    const QString token = m_webServer->streamToken();
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token),
        QByteArrayLiteral("bytes=0-"));
    m_preferences->setDownloadSeeking(false);
    m_webServer->setUsenetStreamResolver({});

    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 0-%1/%2").arg(kSize - 1).arg(kSize));
    QCOMPARE(qint64(resp.rawBody.size()), kSize);
    QVERIFY(isPattern(resp.rawBody, 0));
    // asked again from the write head, which renews the boost / stream focus there
    QVERIFY(fetchedAlways);
    QCOMPARE(offsets.first(), qint64(0));
    QVERIFY(offsets.contains(kHave));
}

void tst_WebServer::previewStreamKeepsMovingAtAHole()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // VLC reads ahead in a thread that takes a seek only between two reads: a read held
    // at a hole hung every later seek. Bytes before the hole have to keep coming.
    constexpr qint64 kSize = 1024 * 1024;
    constexpr qint64 kHave = 300 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    bool filled = false;
    m_webServer->setUsenetStreamResolver([&](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = filled ? kSize : kHave;
        return src;
    });
    const auto restore = qScopeGuard([this] { m_webServer->setUsenetStreamResolver({}); });

    QNetworkRequest req(QUrl(baseUrl() + QStringLiteral("/api/v1/usenet/item/0/preview?token=%1")
                                             .arg(m_webServer->streamToken())));
    const std::unique_ptr<QNetworkReply> reply(m_nam.get(req));
    QByteArray body;
    int reads = 0;
    connect(reply.get(), &QNetworkReply::readyRead, this, [&] {
        body += reply->readAll();
        ++reads;
    });
    // most of it at once
    QTRY_VERIFY_WITH_TIMEOUT(body.size() >= kHave - 64 * 1024, 5000);
    // then still coming, never past the hole
    const int before = reads;
    QTRY_VERIFY_WITH_TIMEOUT(reads >= before + 4, 5000);
    QVERIFY(body.size() < kHave);
    QVERIFY(!reply->isFinished());

    filled = true;
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    body += reply->readAll();
    QCOMPARE(qint64(body.size()), kSize);
    QVERIFY(isPattern(body, 0));
}

void tst_WebServer::previewPassesHolesWhileNobodySends()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 1024 * 1024;
    constexpr qint64 kFrom = 300 * 1024;
    constexpr qint64 kTo = 700 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.avi"), kSize);
    QVERIFY(!path.isEmpty());

    bool idle = true;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64 offset, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.avi");
        src.totalSize = kSize;
        src.availableEnd = offset < kFrom ? kFrom : offset < kTo ? offset : kSize;
        if (idle)
            src.idleGaps = {kFrom, kTo - 1};
        return src;
    });
    m_preferences->setDownloadSeeking(true);
    const auto restore = qScopeGuard([this] {
        m_preferences->setDownloadSeeking(false);
        m_preferences->setPreviewSkipsGaps(true);
        m_webServer->setEd3kStreamResolver({});
    });
    const auto get = [&](const QByteArray& agent, QChar root, qint64 from) {
        QNetworkRequest req(QUrl(baseUrl() + QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                                                 .arg(QString(64, root), m_webServer->streamToken())));
        req.setRawHeader("User-Agent", agent);
        req.setRawHeader("Range", "bytes=" + QByteArray::number(from) + "-");
        return std::unique_ptr<QNetworkReply>(m_nam.get(req));
    };

    // from the start through the hole, and a seek into it, whatever the player
    QVERIFY(m_preferences->previewSkipsGaps());
    const auto whole = get("VLC/3.0.24 LibVLC/3.0.24", u'd', 0);
    const auto seek = get("AppleCoreMedia/1.0.0 (Macintosh; U; Intel Mac OS X)", u'd', kFrom + 5000);
    const auto other = get("mpv 0.40", u'e', kFrom + 5000);
    QTRY_VERIFY_WITH_TIMEOUT(whole->isFinished() && seek->isFinished() && other->isFinished(), 10000);
    QCOMPARE(seek->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 206);
    const QByteArray body = whole->readAll();
    QCOMPARE(qint64(body.size()), kSize);
    QVERIFY(isPattern(body.first(kFrom), 0));
    QCOMPARE(body.mid(kFrom, kTo - kFrom), QByteArray(kTo - kFrom, '\0'));
    QVERIFY(isPattern(body.mid(kTo), kTo));
    QCOMPARE(seek->readAll(), body.mid(kFrom + 5000));
    QCOMPARE(other->readAll(), body.mid(kFrom + 5000));

    // switched off, and while a source sends: waits in the hole
    m_preferences->setPreviewSkipsGaps(false);
    const auto off = get("VLC/3.0.24 LibVLC/3.0.24", u'a', kFrom + 5000);
    QTest::qWait(4000);
    QVERIFY(!off->isFinished());
    m_preferences->setPreviewSkipsGaps(true);
    QTRY_VERIFY_WITH_TIMEOUT(off->isFinished(), 5000);   // taken up at once

    idle = false;
    const auto sending = get("VLC/3.0.24 LibVLC/3.0.24", u'f', kFrom + 5000);
    QTest::qWait(4000);
    QVERIFY(!sending->isFinished());
}

/// player=name: the page for a navigation, the stream for a player that got the same link
void tst_WebServer::playerPageOnlyForABrowserOpeningIt()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writePattern(dir, QStringLiteral("movie.mp4"), 4096);
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false,
                              eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"));
    QVERIFY(server->isRunning());
    server->setHosterStreamResolver([&](const QString&, qint64, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, 4096}};
        src.fileName = QStringLiteral("movie.mp4");
        src.totalSize = src.availableEnd = 4096;
        return src;
    });
    const auto get = [&](const QString& token, const QByteArray& accept) {
        QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/api/v1/hoster/7/preview?token=%2"
                                                "&player=%3").arg(argStr(server->port()), token,
                                                     QStringLiteral("a%20%3Cb%3E%26%5BHtmlLang%5D.mp4"))));
        req.setRawHeader("User-Agent", "Mozilla/5.0");
        req.setRawHeader("Accept", accept);
        std::unique_ptr<QNetworkReply> reply(m_nam.get(req));
        QSignalSpy done(reply.get(), &QNetworkReply::finished);
        if (!reply->isFinished())
            done.wait(5000);
        return reply;
    };
    const auto status = [](const std::unique_ptr<QNetworkReply>& r) {
        return r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    };

    const auto page = get(server->streamToken(), "text/html,application/xhtml+xml,*/*;q=0.8");
    QCOMPARE(status(page), 200);
    QVERIFY(page->rawHeader("Content-Type").startsWith("text/html"));
    QVERIFY(page->rawHeader("Content-Security-Policy").contains("default-src 'none'"));
    const QByteArray html = page->readAll();
    QVERIFY(html.contains("<title>a &lt;b&gt;&amp;[HtmlLang].mp4</title>"));
    QVERIFY(!html.contains("{{"));
    QVERIFY(!html.contains(server->streamToken().toUtf8()));

    QCOMPARE(get(server->streamToken(), "*/*")->readAll().size(), 4096);
    QCOMPARE(status(get(QStringLiteral("wrong"), "text/html")), 401);
}

/// Chrome ends at the first broken frame for good, and never asks again after a 416: no filler
/// for a browser, and a start in a hole gets its headers at once
void tst_WebServer::previewInABrowserWaitsInHolesHeadersSent()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 1024 * 1024;
    constexpr qint64 kFrom = 300 * 1024;
    constexpr qint64 kTo = 700 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mp4"), kSize);
    QVERIFY(!path.isEmpty());

    bool held = false;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64 offset, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mp4");
        src.totalSize = kSize;
        src.availableEnd = held || offset >= kTo ? kSize : qMax(offset, kFrom);
        if (!held)
            src.idleGaps = {kFrom, kTo - 1};
        return src;
    });
    m_preferences->setDownloadSeeking(true);
    const auto restore = qScopeGuard([this] {
        m_preferences->setDownloadSeeking(false);
        m_webServer->setEd3kStreamResolver({});
    });
    QVERIFY(m_preferences->previewSkipsGaps());

    QNetworkRequest req(QUrl(baseUrl() + QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                                             .arg(QString(64, u'c'), m_webServer->streamToken())));
    req.setRawHeader("User-Agent", "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
                                   "(KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36");
    req.setRawHeader("Range", "bytes=" + QByteArray::number(kFrom + 5000) + "-");
    const std::unique_ptr<QNetworkReply> reply(m_nam.get(req));
    QSignalSpy headers(reply.get(), &QNetworkReply::metaDataChanged);
    QTRY_VERIFY_WITH_TIMEOUT(!headers.isEmpty(), 2000);
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 206);
    QCOMPARE(reply->rawHeader("Content-Range"), QByteArray("bytes " + QByteArray::number(kFrom + 5000) + "-"
                                                           + QByteArray::number(kSize - 1) + "/" + QByteArray::number(kSize)));
    // past the 3 s after which other players get filler
    QTest::qWait(4000);
    QVERIFY(!reply->isFinished());
    QCOMPARE(reply->bytesAvailable(), 0);

    held = true;   // the real bytes, nothing else
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    const QByteArray body = reply->readAll();
    QCOMPARE(qint64(body.size()), kSize - kFrom - 5000);
    QVERIFY(isPattern(body, kFrom + 5000));
}

void tst_WebServer::previewStreamEndsShortWhenTheItemGoes()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Removed while a player streams it: what was there, then the connection goes,
    // not a player waiting on bytes that never come — and never the zeros past it
    constexpr qint64 kSize = 1024 * 1024;
    constexpr qint64 kHave = 300 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    QElapsedTimer since;
    since.start();
    m_webServer->setUsenetStreamResolver([&](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        if (since.elapsed() > 600)
            return src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = kHave;
        return src;
    });

    QNetworkRequest req(QUrl(baseUrl() + QStringLiteral("/api/v1/usenet/item/0/preview?token=%1")
                                             .arg(m_webServer->streamToken())));
    QNetworkReply* reply = m_nam.get(req);
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer::singleShot(10000, &loop, &QEventLoop::quit);
    loop.exec();
    m_webServer->setUsenetStreamResolver({});

    QVERIFY2(reply->isFinished(), "the connection should close with the item");
    QVERIFY2(since.elapsed() < 5000, "ended with the item, not at a timeout");
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 200);
    QVERIFY(reply->error() != QNetworkReply::NoError);
    const QByteArray body = reply->readAll();
    QCOMPARE(qint64(body.size()), kHave);
    QVERIFY(isPattern(body, 0));
    reply->deleteLater();
}
void tst_WebServer::previewWaitsForBytesThatHaveNotArrivedYet()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    constexpr qint64 kSize = 200 * 1024;
    constexpr qint64 kLate = 100 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    // Nothing has landed when the request arrives; the first 100 KiB shows up a
    // moment later. This is playback catching up with the write head, which is
    // normal rather than an error — and the wait must not block the event loop,
    // or the very downloads being waited for would stop.
    QElapsedTimer since;
    since.start();
    m_webServer->setUsenetStreamResolver([path, &since](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = since.elapsed() > 800 ? kSize : since.elapsed() > 400 ? kLate : 0;
        return src;
    });
    m_preferences->setDownloadSeeking(true);

    const QString token = m_webServer->streamToken();
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token),
        QByteArrayLiteral("bytes=0-"));
    m_preferences->setDownloadSeeking(false);

    // Answered, not refused. A zero-byte 206 reads as end-of-stream and every
    // player stops there. The rest follows on the same answer as it lands.
    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(qint64(resp.rawBody.size()), kSize);
    QVERIFY(isPattern(resp.rawBody, 0));

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::usenetPreviewFetchesWithSeekingOff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 200 * 1024;
    constexpr qint64 kLate = 100 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    // a click asks for these bytes: fetched first and waited for, not the preallocated zeros
    QList<bool> fetches;
    QElapsedTimer since;
    since.start();
    m_webServer->setUsenetStreamResolver([&](const UsenetStreamRequest& ask) {
        fetches << ask.fetch;
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, kSize}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = since.elapsed() > 800 ? kSize : since.elapsed() > 400 ? kLate : 0;
        return src;
    });
    QVERIFY(!m_preferences->downloadSeeking());
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(m_webServer->streamToken()),
        QByteArrayLiteral("bytes=0-"));
    m_webServer->setUsenetStreamResolver({});

    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(qint64(resp.rawBody.size()), kSize);
    QVERIFY(fetches.size() > 1);
    QVERIFY(std::ranges::all_of(fetches, [](bool f) { return f; }));
}

void tst_WebServer::hosterPreviewFetchesWithSeekingOff()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 300 * 1024;
    constexpr qint64 kSeek = 100 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    // no resolver: not built with hosters
    auto resp = sendRanged(
        QStringLiteral("/api/v1/hoster/7/preview?token=%1").arg(m_webServer->streamToken()),
        QByteArrayLiteral("bytes=0-"));
    QCOMPARE(resp.statusCode, 503);

    QElapsedTimer since;
    since.start();
    QList<std::tuple<QString, qint64, bool>> asks;
    m_webServer->setHosterStreamResolver([&](const QString& id, qint64 offset, bool fetch) {
        asks.append({id, offset, fetch});
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.pieces = {{path, 0, 0, kSize}};
        src.availableEnd = fetch ? (since.elapsed() > 400 ? kSize : offset) : 0;
        return src;
    });

    // seeking on or off: asked from the seek offset with fetch, the answer waits for the bytes
    for (const bool seeking : {false, true}) {
        asks.clear();
        since.restart();
        m_preferences->setDownloadSeeking(seeking);
        resp = sendRanged(
            QStringLiteral("/api/v1/hoster/7/preview?token=%1").arg(m_webServer->streamToken()),
            QByteArrayLiteral("bytes=%1-").replace("%1", QByteArray::number(kSeek)));
        m_preferences->setDownloadSeeking(false);
        QCOMPARE(resp.statusCode, 206);
        QCOMPARE(qint64(resp.rawBody.size()), kSize - kSeek);
        QVERIFY(asks.size() > 1);
        QVERIFY(std::ranges::all_of(asks, [](const auto& a) {
            return std::get<0>(a) == QStringLiteral("7") && std::get<1>(a) >= kSeek && std::get<2>(a);
        }));
    }

    m_webServer->setHosterStreamResolver({});
}

void tst_WebServer::hosterPreviewRefusesWhatNoPlayerTakes()
{
    m_webServer->setHosterStreamResolver([](const QString& id, qint64, bool) {
        UsenetStreamSource src;
        src.found = id == QStringLiteral("1");
        src.fileName = QStringLiteral("movie.part1.rar");
        src.notSeekableReason = QStringLiteral("Packed in an archive: no preview before the extraction");
        return src;
    });
    const QString token = m_webServer->streamToken();
    auto resp = sendRanged(QStringLiteral("/api/v1/hoster/1/preview?token=%1").arg(token),
                           QByteArrayLiteral("bytes=0-"));
    QCOMPARE(resp.statusCode, 406);
    resp = sendRanged(QStringLiteral("/api/v1/hoster/2/preview?token=%1").arg(token),
                      QByteArrayLiteral("bytes=0-"));
    QCOMPARE(resp.statusCode, 404);
    // the stream token is required
    resp = sendRanged(QStringLiteral("/api/v1/hoster/1/preview"), QByteArrayLiteral("bytes=0-"));
    QVERIFY(resp.statusCode == 401 || resp.statusCode == 403);
    m_webServer->setHosterStreamResolver({});
}

void tst_WebServer::previewWaitGoesOnWhileTheDownloadGrows()
{
    // A seek's bytes may queue behind what the sources were asked before it. While the
    // download gains bytes the player is held, not sent the 416 that stops it for good.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), 1024);
    QElapsedTimer since;
    since.start();
    constexpr qint64 kThere = 17000;   // past the 15 s Usenet wait
    m_webServer->setUsenetStreamResolver([&](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, 1024}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = 1024;
        src.progress = since.elapsed();
        src.availableEnd = since.elapsed() > kThere ? 1024 : 512;
        return src;
    });
    const auto restore = qScopeGuard([this] { m_webServer->setUsenetStreamResolver({}); });
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(m_webServer->streamToken()),
        QByteArrayLiteral("bytes=700-"));
    QCOMPARE(resp.statusCode, 206);
    QVERIFY(since.elapsed() >= kThere);
    QCOMPARE(resp.rawBody.size(), qsizetype(1024 - 700));
}

void tst_WebServer::previewEndProbeIsNotWaitedOut()
{
    // VLC probes the byte after the end (trailing moov). Nothing is "available"
    // there, ever: the answer is the EOF 416 at once, not one after the wait.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), 1024);
    qint64 lowest = std::numeric_limits<qint64>::max();
    m_webServer->setUsenetStreamResolver([path, &lowest](const UsenetStreamRequest& ask) {
        lowest = qMin(lowest, ask.wantOffset);
        UsenetStreamSource src;
        src.found = true;
        src.pieces = {{path, 0, 0, 1024}};
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = 1024;
        src.availableEnd = 512;
        return src;
    });
    const auto restore = qScopeGuard([this] { m_webServer->setUsenetStreamResolver({}); });
    // a start over 64 bits is past the end too, not byte 0
    for (const QByteArray& range : {QByteArrayLiteral("bytes=1024-"), QByteArrayLiteral("bytes=18446744073709551616-")}) {
        QElapsedTimer elapsed;
        elapsed.start();
        const auto resp = sendRanged(
            QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(m_webServer->streamToken()), range);
        QCOMPARE(resp.statusCode, 416);
        QVERIFY2(elapsed.elapsed() < 2000, "an end probe must not wait");
    }
    QCOMPARE(lowest, qint64(1024));     // the download is never sent back to the start
}

void tst_WebServer::previewRangeForms_data()
{
    QTest::addColumn<QByteArray>("range");
    QTest::addColumn<int>("status");
    QTest::addColumn<qint64>("from");
    QTest::newRow("last 1024") << QByteArray("bytes=-1024") << 206 << qint64(100000 - 1024);
    QTest::newRow("Stremio's stray number") << QByteArray("bytes=-65390-145") << 206 << qint64(100000 - 65390);
    QTest::newRow("more than the file") << QByteArray("bytes=-200000") << 206 << qint64(0);
    QTest::newRow("more than 64 bits") << QByteArray("bytes=-99999999999999999999") << 206 << qint64(0);
    QTest::newRow("none") << QByteArray("bytes=-0") << 416 << qint64(-1);
    QTest::newRow("no number") << QByteArray("bytes=-") << 416 << qint64(-1);
    QTest::newRow("several") << QByteArray("bytes=-5,0-1") << 416 << qint64(-1);
    QTest::newRow("end past 64 bits") << QByteArray("bytes=100-18446744073709551616") << 206 << qint64(100);
    QTest::newRow("start past 64 bits") << QByteArray("bytes=18446744073709551616-") << 416 << qint64(-1);
    QTest::newRow("both past 64 bits") << QByteArray("bytes=18446744073709551616-18446744073709551617")
                                       << 416 << qint64(-1);
    QTest::newRow("largest 64-bit start") << QByteArray("bytes=9223372036854775807-") << 416 << qint64(-1);
}

void tst_WebServer::previewRangeForms()
{
    QFETCH(QByteArray, range);
    QFETCH(int, status);
    QFETCH(qint64, from);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 100000;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    m_webServer->setEd3kFileResolver([&path](const QString&, QString& p, QString& name) {
        p = path;
        name = QStringLiteral("movie.mkv");
        return true;
    });
    const auto restore = qScopeGuard([this] { m_webServer->setEd3kFileResolver({}); });

    const auto resp = sendRanged(QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                                     .arg(QString(64, u'b'), m_webServer->streamToken()), range);
    QCOMPARE(resp.statusCode, status);
    if (status == 206) {
        QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
                 QStringLiteral("bytes %1-%2/%3").arg(from).arg(kSize - 1).arg(kSize));
        QCOMPARE(qint64(resp.rawBody.size()), kSize - from);
        QVERIFY(isPattern(resp.rawBody, from));
    } else {
        QCOMPARE(resp.headers.value(QStringLiteral("content-range")), QStringLiteral("bytes */%1").arg(kSize));
    }
}

void tst_WebServer::previewSuffixRangeWaitsAtTheTail()
{
    // The index of an MKV/MP4 not here yet: fetched first and waited for, as with a start
    // given; the lookup of the size must not send the download back to the head.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 512 * 1024;
    constexpr qint64 kTail = 65390;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QElapsedTimer since;
    since.start();
    QList<qint64> offsets;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64 offset, bool) {
        offsets << offset;
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.pieces = {{path, 0, 0, kSize}};
        src.availableEnd = offset >= kSize ? offset : since.elapsed() > 600 ? kSize : qMax<qint64>(offset, 1024);
        return src;
    });
    m_preferences->setDownloadSeeking(true);
    const auto restore = qScopeGuard([this] {
        m_preferences->setDownloadSeeking(false);
        m_webServer->setEd3kStreamResolver({});
    });
    const auto resp = sendRanged(QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                                     .arg(QString(64, u'a'), m_webServer->streamToken()),
                                 QByteArrayLiteral("bytes=-65390-145"));
    QCOMPARE(resp.statusCode, 206);
    QVERIFY(since.elapsed() >= 600);
    QCOMPARE(qint64(resp.rawBody.size()), kTail);
    QVERIFY(isPattern(resp.rawBody, kSize - kTail));
    QVERIFY(offsets.size() > 2);
    QCOMPARE(offsets.takeFirst(), kStreamSizeProbe);   // once
    QVERIFY(std::ranges::all_of(offsets, [](qint64 o) { return o >= kSize - kTail && o < kSize; }));
}

void tst_WebServer::previewSuffixRangeInABrowserSendsHeadersFirst()
{
    // as previewInABrowserWaitsInHolesHeadersSent, the start counted from the end
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 256 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mp4"), kSize);
    bool held = false;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64 offset, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mp4");
        src.totalSize = kSize;
        src.pieces = {{path, 0, 0, kSize}};
        src.availableEnd = held ? kSize : qMax<qint64>(offset, 1024);
        return src;
    });
    m_preferences->setDownloadSeeking(true);
    const auto restore = qScopeGuard([this] {
        m_preferences->setDownloadSeeking(false);
        m_webServer->setEd3kStreamResolver({});
    });
    QNetworkRequest req(QUrl(baseUrl() + QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                                             .arg(QString(64, u'c'), m_webServer->streamToken())));
    req.setRawHeader("User-Agent", "Mozilla/5.0 Chrome/159.0.0.0");
    req.setRawHeader("Range", "bytes=-1000");
    const std::unique_ptr<QNetworkReply> reply(m_nam.get(req));
    QSignalSpy headers(reply.get(), &QNetworkReply::metaDataChanged);
    QTRY_VERIFY_WITH_TIMEOUT(!headers.isEmpty(), 2000);
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 206);
    QCOMPARE(reply->rawHeader("Content-Range"), QByteArray("bytes 261144-262143/262144"));
    QVERIFY(!reply->isFinished());
    held = true;
    QTRY_VERIFY_WITH_TIMEOUT(reply->isFinished(), 5000);
    QVERIFY(isPattern(reply->readAll(), kSize - 1000));
}

void tst_WebServer::previewSuffixRangeWithoutATotal()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), 4096);
    qint64 length = 4096;
    m_webServer->setUsenetStreamResolver([&](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.availableEnd = 4096;
        src.pieces = {{path, 0, 0, length}};
        return src;
    });
    const auto restore = qScopeGuard([this] { m_webServer->setUsenetStreamResolver({}); });
    const QString url = QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(m_webServer->streamToken());

    // an extraction still writing: its end is not the file's, said at once
    QElapsedTimer elapsed;
    elapsed.start();
    QCOMPARE(sendRanged(url, QByteArrayLiteral("bytes=-100")).statusCode, 416);
    QVERIFY(elapsed.elapsed() < 2000);

    // sized from the disk
    length = 0;
    const auto resp = sendRanged(url, QByteArrayLiteral("bytes=-100"));
    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")), QStringLiteral("bytes 3996-4095/4096"));
}

void tst_WebServer::ed3kPreviewSeekWaitsForTheBytesWhenSeekingIsOn()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 512 * 1024;
    constexpr qint64 kSeek = 300 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    // A seek past what is held: the resolver is asked from the seek offset (that
    // is what has the blocks fetched first) and the answer waits for them.
    QElapsedTimer since;
    since.start();
    QList<qint64> offsets;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64 offset, bool) {
        offsets << offset;
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.pieces = {{path, 0, 0, kSize}};
        src.availableEnd = since.elapsed() > 400 ? kSize : offset;
        return src;
    });
    m_preferences->setDownloadSeeking(true);

    const QString root(64, QLatin1Char('a'));
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/downloads/%1/preview?token=%2").arg(root, m_webServer->streamToken()),
        QByteArrayLiteral("bytes=%1-").replace("%1", QByteArray::number(kSeek)));

    m_preferences->setDownloadSeeking(false);
    m_webServer->setEd3kStreamResolver({});

    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(qint64(resp.rawBody.size()), kSize - kSeek);
    QVERIFY(offsets.size() > 1);
    QCOMPARE(offsets.first(), kSeek);
    QVERIFY(std::ranges::all_of(offsets, [](qint64 o) { return o >= kSeek; }));
}

void tst_WebServer::ed3kPreviewSeekSteersFromTheNewestPlayerOnly()
{
    // VLC seeks: it hangs up and asks again from elsewhere. The old wait stops, and
    // while two requests run only the newest steers what is fetched first.
    constexpr qint64 kSize = 64 * 1024 * 1024;
    constexpr qint64 kOld = 1024;
    constexpr qint64 kNew = 32 * 1024 * 1024;
    QList<std::pair<qint64, bool>> calls;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64 offset, bool steer) {
        calls.append({offset, steer});
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.pieces = {{QStringLiteral("/nonexistent"), 0, 0, kSize}};
        src.availableEnd = offset;   // never there
        return src;
    });
    m_preferences->setDownloadSeeking(true);
    const auto restore = qScopeGuard([this] {
        m_preferences->setDownloadSeeking(false);
        m_webServer->setEd3kStreamResolver({});
    });

    const QString root(64, QLatin1Char('c'));
    const QByteArray path = QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                                .arg(root, m_webServer->streamToken()).toUtf8();
    auto open = [&](qint64 from) {
        auto* sock = new QTcpSocket(this);
        sock->connectToHost(QHostAddress::LocalHost, m_port);
        if (!sock->waitForConnected(3000))
            return sock;
        sock->write("GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes="
                    + QByteArray::number(from) + "-\r\n\r\n");
        sock->flush();
        return sock;
    };
    auto asked = [&](qint64 offset, bool steer) {
        return std::ranges::count(calls, std::pair{offset, steer});
    };

    QTcpSocket* a = open(kOld);
    QTRY_VERIFY(asked(kOld, true) >= 2);
    QTcpSocket* b = open(kNew);
    QTRY_VERIFY(asked(kNew, true) >= 2);
    // a still waits, but steers no more
    QTRY_VERIFY(asked(kOld, false) >= 2);

    // a hangs up: its wait ends
    a->abort();
    a->deleteLater();
    QTest::qWait(600);
    const auto oldCalls = asked(kOld, false) + asked(kOld, true);
    QTest::qWait(1000);
    QCOMPARE(asked(kOld, false) + asked(kOld, true), oldCalls);
    // b goes on steering
    QVERIFY(asked(kNew, false) == 0);
    b->abort();
    b->deleteLater();
}

void tst_WebServer::ed3kPreviewIgnoresTheStreamResolverWhenSeekingIsOff()
{
    // Off (the default): the file resolver serves the part file as it is
    bool asked = false;
    m_webServer->setEd3kStreamResolver([&](const QString&, qint64, bool) {
        asked = true;
        return UsenetStreamSource{};
    });
    QVERIFY(!m_preferences->downloadSeeking());
    const QString root(64, QLatin1Char('b'));
    (void)sendRanged(
        QStringLiteral("/api/v1/downloads/%1/preview?token=%2").arg(root, m_webServer->streamToken()),
        QByteArrayLiteral("bytes=0-"));
    m_webServer->setEd3kStreamResolver({});
    QVERIFY(!asked);
}

void tst_WebServer::previewOfAFinishedFileOnASlowDrive()
{
    // its size is asked on a worker: the request is held, then answered as from a local disk
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 5000;
    QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());
    setManualFolderMounts({dir.path()});
    const auto restore = qScopeGuard([this] {
        setManualFolderMounts({});
        m_webServer->setEd3kFileResolver({});
        m_webServer->setUsenetStreamResolver({});
    });
    QVERIFY(!cachedFileSize(dir.filePath(QStringLiteral("other.mkv"))));   // taken as slow

    m_webServer->setEd3kFileResolver([&path](const QString&, QString& p, QString& name) {
        p = path;
        name = QStringLiteral("movie.mkv");
        return true;
    });
    const QString url = QStringLiteral("/api/v1/downloads/%1/preview?token=%2")
                            .arg(QString(64, QLatin1Char('b')), m_webServer->streamToken());
    auto resp = sendRanged(url, QByteArrayLiteral("bytes=1000-1099"));
    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.rawBody.size(), qsizetype(100));
    QCOMPARE(quint8(resp.rawBody.at(0)), quint8(1000 & 0xFF));
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")), QStringLiteral("bytes 1000-1099/%1").arg(kSize));

    path = dir.filePath(QStringLiteral("deleted.mkv"));
    resp = sendRanged(url, QByteArrayLiteral("bytes=0-99"));
    QCOMPARE(resp.statusCode, 404);

    // no size known (some hoster links): it comes from the disk, on a worker too
    const QString sized = writePattern(dir, QStringLiteral("nosize.mkv"), kSize);
    m_webServer->setUsenetStreamResolver([sized](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("nosize.mkv");
        src.availableEnd = kSize;
        src.pieces = {{sized, 0, 0, 0}};
        return src;
    });
    resp = sendRanged(QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(m_webServer->streamToken()),
                      QByteArrayLiteral("bytes=1000-1099"));
    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")), QStringLiteral("bytes 1000-1099/%1").arg(kSize));
}

void tst_WebServer::torrentPreviewWaitsAndFetches()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 512 * 1024;
    constexpr qint64 kSeek = 300 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    QElapsedTimer since;
    since.start();
    QList<qint64> offsets;
    bool fetchedAlways = true;
    QString askedId;
    int askedFile = -2;
    m_webServer->setBtStreamResolver([&](const QString& id, int file, qint64 offset, bool fetch) {
        askedId = id;
        askedFile = file;
        offsets << offset;
        fetchedAlways = fetchedAlways && fetch;
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.pieces = {{path, 0, 0, kSize}};
        src.availableEnd = since.elapsed() > 400 ? kSize : offset;
        return src;
    });
    // the switch is for eD2K and ed3k: a torrent preview always fetches
    QVERIFY(!m_preferences->downloadSeeking());

    const auto resp = sendRanged(
        QStringLiteral("/api/v1/torrents/bt:v1:%1/2/preview?token=%2")
            .arg(QString(40, QLatin1Char('c')), m_webServer->streamToken()),
        QByteArrayLiteral("bytes=%1-").replace("%1", QByteArray::number(kSeek)));

    m_webServer->setBtStreamResolver({});

    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(qint64(resp.rawBody.size()), kSize - kSeek);
    QCOMPARE(askedId, QStringLiteral("bt:v1:") + QString(40, QLatin1Char('c')));
    QCOMPARE(askedFile, 2);
    QVERIFY(offsets.size() > 1);
    QCOMPARE(offsets.first(), kSeek);
    QVERIFY(std::ranges::all_of(offsets, [](qint64 o) { return o >= kSeek; }));
    QVERIFY(fetchedAlways);
}

// Archive Preview on the web: the core's list by the REST API and by a web session
void tst_WebServer::archiveContents_restAndPage()
{
    struct Asked {
        QString kind, id;
        int file = -9;
        bool fetch = false;
    } asked;
    const auto lister = [&asked](const QString& kind, const QString& id, int file, bool fetch,
                                 const std::function<void(const WebServer::ArchiveListed&)>& done) {
        asked = {kind, id, file, fetch};
        if (id == QLatin1StringView("none")) {
            done(std::nullopt);
            return;
        }
        ArchiveSource s;
        s.name = QStringLiteral("x.rar");
        s.index = 2;
        s.size = 900;
        s.waiting = true;
        ArchiveListing l;
        l.typeName = QStringLiteral("RAR");
        l.status = ArchiveListing::Status::Incomplete;
        l.marks = {QStringLiteral("Solid")};
        l.fileCount = 1;
        ArchiveListing::Row r;
        r.name = QStringLiteral("a/<b>.txt");
        r.size = 7;
        r.crc = QStringLiteral("CAFEBABE");
        r.complete = false;
        l.rows = {r};
        // later, as a scan on a worker
        QTimer::singleShot(20, qApp, [done, s, l] { done(std::pair{s, l}); });
    };
    const QString path = QStringLiteral("/api/v1/archives/torrent/bt:v1:%1?fileIndex=2").arg(QString(40, u'c'));
    const QList<std::pair<QByteArray, QByteArray>> key{{"X-Api-Key", m_apiKey.toUtf8()}};
    QCOMPARE(sendRaw(m_port, "GET", path, {}, {}, key).statusCode, 503);
    m_webServer->setArchiveLister(lister);
    const auto off = qScopeGuard([this] { m_webServer->setArchiveLister({}); });

    const Response ok = sendRaw(m_port, "GET", path, {}, {}, key);
    QCOMPARE(ok.statusCode, 200);
    QCOMPARE(asked.kind, QStringLiteral("torrent"));
    QCOMPARE(asked.id, QStringLiteral("bt:v1:") + QString(40, u'c'));
    QCOMPARE(asked.file, 2);
    QVERIFY(asked.fetch);
    const QJsonObject o = QJsonDocument::fromJson(ok.rawBody).object();
    QCOMPARE(o.value(QStringLiteral("status")).toString(), QStringLiteral("incomplete"));
    QVERIFY(o.value(QStringLiteral("waiting")).toBool());
    QCOMPARE(o.value(QStringLiteral("format")).toString(), QStringLiteral("RAR"));
    const QJsonObject row = o.value(QStringLiteral("items")).toArray().at(0).toObject();
    QCOMPARE(row.value(QStringLiteral("name")).toString(), QStringLiteral("a/<b>.txt"));
    QCOMPARE(row.value(QStringLiteral("crc")).toString(), QStringLiteral("CAFEBABE"));
    QVERIFY(!row.value(QStringLiteral("here")).toBool(true));
    // nothing about the core's disk
    QVERIFY(!o.contains(QStringLiteral("path")) && !o.contains(QStringLiteral("volumes")));

    QCOMPARE(sendRaw(m_port, "GET", path + QStringLiteral("&fetch=false"), {}, {}, key).statusCode, 200);
    QVERIFY(!asked.fetch);
    QCOMPARE(sendRaw(m_port, "GET", QStringLiteral("/api/v1/archives/usenet/none"), {}, {}, key).statusCode, 404);
    QCOMPARE(sendRaw(m_port, "GET", QStringLiteral("/api/v1/archives/other/x"), {}, {}, key).statusCode, 400);
    QCOMPARE(sendRaw(m_port, "GET", path).statusCode, 401);

    // the page's own request: a session, no API key; a guest's look changes no download
    auto server = startUsenetUi(nullptr);
    server->setArchiveLister(lister);
    const QString web = QStringLiteral("/archive/contents?kind=ed2k&id=%1&file=0").arg(QString(32, u'a'));
    QCOMPARE(sendRaw(server->port(), "GET", web).statusCode, 401);
    const QString admin = webLogin(server->port(), QStringLiteral("admin-pw"));
    const QJsonObject page = QJsonDocument::fromJson(
        rawGetBody(server->port(), web + QStringLiteral("&ses=") + admin).toUtf8()).object();
    QCOMPARE(page.value(QStringLiteral("items")).toArray().size(), 1);
    QCOMPARE(asked.kind, QStringLiteral("ed2k"));
    QVERIFY(asked.fetch);
    const QString guest = webLogin(server->port(), QStringLiteral("guest-pw"));
    QVERIFY(rawGetBody(server->port(), web + QStringLiteral("&ses=") + guest).contains(QStringLiteral("items")));
    QVERIFY(!asked.fetch);
    // the template's script is whole: no [placeholder] of it was replaced
    const QString html = rawGetBody(server->port(), QStringLiteral("/?w=transfer&ses=") + admin);
    QVERIFY(html.contains(QStringLiteral("u[+i]")));
    QVERIFY(html.contains(QStringLiteral("function showContents(")));
    server->stop();
}

void tst_WebServer::torrentPreviewOfASkippedFileIsRefused()
{
    // not selected for download: said at once, not waited for
    m_webServer->setBtStreamResolver([](const QString&, int, qint64, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = 1000;
        src.notSeekableReason = QStringLiteral("not selected");
        return src;
    });
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/torrents/bt:v1:%1/-1/preview?token=%2")
            .arg(QString(40, QLatin1Char('d')), m_webServer->streamToken()),
        QByteArrayLiteral("bytes=0-"));
    m_webServer->setBtStreamResolver({});
    QCOMPARE(resp.statusCode, 406);
}

void tst_WebServer::previewLinksCarryAWorkingToken()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    constexpr qint64 kSize = 16 * 1024;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    const auto reset = qScopeGuard([this] {
        m_webServer->setTorrentBackend(nullptr);
        m_webServer->setBtStreamResolver({});
        m_webServer->setEd3kFileResolver({});
    });
    Response r;
#ifdef EMULE_HAVE_BITTORRENT
    // torrent: the link is the stream route with a fresh token, absolute over HTTP
    FakeTorrentBackend fake;
    m_webServer->setTorrentBackend(&fake);
    m_webServer->setBtStreamResolver([&](const QString&, int, qint64, bool) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = kSize;
        src.availableEnd = kSize;
        src.complete = true;
        src.pieces = {{path, 0, 0, kSize}};
        return src;
    });
    const QString idUrl = QString::fromLatin1(QUrl::toPercentEncoding(FakeTorrentBackend::idA(), ":"));
    r = sendRequest("GET", QStringLiteral("/api/v1/torrents/%1/-1/preview-link").arg(idUrl));
    QCOMPARE(r.statusCode, 200);
    const QJsonObject link = r.json.object();
    const QString token = link.value(QStringLiteral("token")).toString();
    QCOMPARE(token.size(), 32);
    QVERIFY(token != m_webServer->streamToken());
    QCOMPARE(link.value(QStringLiteral("path")).toString(),
             QStringLiteral("/api/v1/torrents/%1/-1/preview?token=%2").arg(idUrl, token));
    const QUrl url(link.value(QStringLiteral("url")).toString());
    QVERIFY2(url.isValid() && !url.host().isEmpty(), qPrintable(url.toString()));
    QCOMPARE(url.port(), int(m_webServer->port()));
    QCOMPARE(url.path(QUrl::FullyEncoded) + QStringLiteral("?") + url.query(),
             link.value(QStringLiteral("path")).toString());

    const auto played = sendRanged(link.value(QStringLiteral("path")).toString(), QByteArrayLiteral("bytes=0-"));
    QCOMPARE(played.statusCode, 206);
    QCOMPARE(qint64(played.rawBody.size()), kSize);

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/bt:v1:%1/0/preview-link")
                                    .arg(QString(40, QLatin1Char('c')))).statusCode, 404);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/%1/-2/preview-link").arg(idUrl)).statusCode, 400);
    // the key is required, as for every call
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/%1/0/preview-link").arg(idUrl),
                         {}, false).statusCode, 401);
#endif

    // downloads: unknown hash 404, malformed 400, an ed3k root by its resolver
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/downloads/%1/preview-link")
                                    .arg(QString(32, QLatin1Char('a')))).statusCode, 404);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/downloads/%1/preview-link")
                                    .arg(QString(32, QLatin1Char('z')))).statusCode, 400);
    m_webServer->setEd3kFileResolver([&](const QString&, QString& p, QString& name) {
        p = path;
        name = QStringLiteral("movie.mkv");
        return true;
    });
    const QString root(64, QLatin1Char('e'));
    r = sendRequest("GET", QStringLiteral("/api/v1/downloads/%1/preview-link").arg(root));
    QCOMPARE(r.statusCode, 200);
    const auto ed3k = sendRanged(r.json.object().value(QStringLiteral("path")).toString(),
                                 QByteArrayLiteral("bytes=0-99"));
    QCOMPARE(ed3k.statusCode, 206);
    QCOMPARE(ed3k.rawBody.size(), 100);

    // Usenet: unknown item 404 (no backend: 503)
    QVERIFY(sendRequest("GET", QStringLiteral("/api/v1/usenet/nope/0/preview-link")).statusCode >= 400);
}

void tst_WebServer::previewGivesUpWhenTheItemDisappears()
{
    // Found on the first call, gone on the next: the user removed the item, or
    // post-processing moved the file, while a player still held the stream open.
    // The wait has to end there rather than run out its full timeout.
    int calls = 0;
    m_webServer->setUsenetStreamResolver([&calls](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        if (calls++ == 0) {
            src.found = true;
            src.fileName = QStringLiteral("movie.mkv");
            src.totalSize = 1024;
            src.availableEnd = 0;      // nothing readable yet -> wait
        }
        return src;
    });

    QElapsedTimer elapsed;
    elapsed.start();

    const QString token = m_webServer->streamToken();
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token), {});

    QCOMPARE(resp.statusCode, 404);
    QVERIFY2(elapsed.elapsed() < 5000, "the wait should end with the item, not time out");

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewStitchesAReadAcrossTwoFiles()
{
    // Phase 6b: the logical file is the `.mkv` inside a stored RAR set, so it
    // lives in several volume files at an offset. A window landing on a volume
    // boundary has to come back as one continuous run of the right bytes —
    // this is the case an off-by-one in the extent walk survives everywhere else.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    constexpr qint64 kHeader = 96;      // stands in for the archive header
    constexpr qint64 kPayload = 4096;

    // Two volumes, each `kHeader` bytes of junk followed by its slice of the
    // logical file. Content encodes its own logical offset, so a wrong seek
    // shows up as wrong bytes rather than merely a wrong length.
    QByteArray logical(2 * kPayload, Qt::Uninitialized);
    for (qsizetype i = 0; i < logical.size(); ++i)
        logical[i] = char((i * 7 + 3) & 0xFF);

    QStringList paths;
    for (int v = 0; v < 2; ++v) {
        const QString path = dir.filePath(QStringLiteral("vol%1.rar").arg(v));
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(kHeader, '#'));
        f.write(logical.mid(int(v * kPayload), int(kPayload)));
        f.close();
        paths << path;
    }

    m_webServer->setUsenetStreamResolver([paths](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.totalSize = 2 * kPayload;
        src.availableEnd = 2 * kPayload;
        src.pieces = {{paths.at(0), 0, kHeader, kPayload},
                      {paths.at(1), kPayload, kHeader, kPayload}};
        return src;
    });

    const QString token = m_webServer->streamToken();
    const QString url = QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token);

    // 200 bytes centred on the seam.
    const auto straddle = sendRanged(url, QByteArrayLiteral("bytes=3996-4195"));
    QCOMPARE(straddle.statusCode, 206);
    QCOMPARE(straddle.rawBody, logical.mid(3996, 200));

    // And the whole logical file in one go, which also proves the header bytes
    // of each volume are skipped rather than served.
    const auto all = sendRanged(url, QByteArrayLiteral("bytes=0-"));
    QCOMPARE(all.statusCode, 206);
    QCOMPARE(all.rawBody, logical);
    QCOMPARE(all.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 0-%1/%2").arg(2 * kPayload - 1).arg(2 * kPayload));

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewRefusesAnUnstreamableReleaseAtOnce()
{
    // A compressed, solid or encrypted archive will never become readable.
    // Waiting out the poll would end in a 416, which reads as "not yet"; 406
    // with the reason says "not ever", and says it before a player opens.
    m_webServer->setUsenetStreamResolver([](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("Some.Release.part01.rar");
        src.notSeekableReason = QStringLiteral("Solid archive — cannot seek without decompressing");
        return src;
    });

    QElapsedTimer elapsed;
    elapsed.start();

    const QString token = m_webServer->streamToken();
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token), {});

    QCOMPARE(resp.statusCode, 406);
    QVERIFY2(resp.rawBody.contains("Solid archive"),
             "the reason has to reach the caller, not just the log");
    QVERIFY2(elapsed.elapsed() < 5000, "an impossible request must not wait out the poll");

    m_webServer->setUsenetStreamResolver({});
}

void tst_WebServer::previewTakesAPieceWithNoLengthFromTheFileOnDisk()
{
    // The shape the ED2K route passes: one piece, no declared length, no total.
    // Its .part file is already preallocated to its final size, so the size on
    // disk is the answer — and this is the only place that branch is exercised,
    // since every Usenet source states its lengths.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    constexpr qint64 kSize = 5000;
    const QString path = writePattern(dir, QStringLiteral("movie.mkv"), kSize);
    QVERIFY(!path.isEmpty());

    m_webServer->setUsenetStreamResolver([path](const UsenetStreamRequest&) {
        UsenetStreamSource src;
        src.found = true;
        src.fileName = QStringLiteral("movie.mkv");
        src.availableEnd = kSize;
        src.pieces = {{path, 0, 0, 0}};       // length 0 — "whatever is on disk"
        return src;
    });

    const QString token = m_webServer->streamToken();
    const auto resp = sendRanged(
        QStringLiteral("/api/v1/usenet/item/0/preview?token=%1").arg(token),
        QByteArrayLiteral("bytes=1000-1099"));

    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.rawBody.size(), qsizetype(100));
    QCOMPARE(quint8(resp.rawBody.at(0)), quint8(1000 & 0xFF));
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 1000-1099/%1").arg(kSize));

    m_webServer->setUsenetStreamResolver({});
}



// ---------------------------------------------------------------------------
// Graphs page — the variables the GRAPHS template section is substituted with.
//
// MFC fills a 500-point ring from its statistics dialog and joins it into
// [GraphDownload]/[GraphUpload]/[GraphConnections] (srchybrid/WebServer.cpp:3027).
// A headless daemon has no dialog, so the same numbers come out of core's StatsHistory
// — and the page also gets them pre-scaled as SVG points, because a template that has
// to run JavaScript to draw is one that shows nothing when JavaScript is off.
// ---------------------------------------------------------------------------

namespace {

/// Samples with distinct, hand-checkable values.
std::vector<StatsGraphSample> makeSamples(int count)
{
    std::vector<StatsGraphSample> samples;
    samples.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        StatsGraphSample s;
        s.seq = static_cast<uint32>(i + 1);
        s.downCurrent = static_cast<float>(i + 1);        // 1, 2, 3 … KB/s
        s.upCurrent = static_cast<float>((i + 1) * 2);
        s.connActive = static_cast<uint32>((i + 1) * 10);
        samples.push_back(s);
    }
    return samples;
}

} // namespace

void tst_WebServer::graphVars_carryTheSeriesOldestFirst()
{
    const auto vars = WebServer::graphVars(makeSamples(3), 100, 100, 500, 500, 120);

    // Oldest first, the order MFC writes and a graph reads left to right.
    QCOMPARE(vars.value(QStringLiteral("GraphConnections")), QStringLiteral("10,20,30"));
    QCOMPARE(vars.value(QStringLiteral("MaxConnections")), QStringLiteral("500"));
}

void tst_WebServer::graphVars_ratesAreBytesPerSecond()
{
    const auto vars = WebServer::graphVars(makeSamples(2), 100, 100, 500, 500, 120);

    // The samples are KB/s; MFC's variables are bytes/s (srchybrid/WebServer.cpp:3038).
    QCOMPARE(vars.value(QStringLiteral("GraphDownload")), QStringLiteral("1024,2048"));
    QCOMPARE(vars.value(QStringLiteral("GraphUpload")), QStringLiteral("2048,4096"));
}

void tst_WebServer::graphVars_pointsStayInsideTheViewBox()
{
    // A rate well over the axis maximum must clamp to the top of the box rather than
    // draw outside it — the capacity pref is a guess, not a limit.
    std::vector<StatsGraphSample> samples = makeSamples(2);
    samples[1].downCurrent = 10000.0f;

    const auto vars = WebServer::graphVars(samples, 100, 100, 500, 500, 120);
    const QStringList points =
        vars.value(QStringLiteral("GraphDownloadPts")).split(u' ', Qt::SkipEmptyParts);

    QCOMPARE(points.size(), 2);
    for (const QString& point : points) {
        const QStringList xy = point.split(u',');
        QCOMPARE(xy.size(), 2);
        const double x = xy[0].toDouble();
        const double y = xy[1].toDouble();
        QVERIFY(x >= 0.0 && x <= 499.0);
        QVERIFY(y >= 0.0 && y <= 120.0);
    }
    // Two samples span the full width, and the over-scale one sits on the ceiling.
    QCOMPARE(points.first(), QStringLiteral("0.0,118.8"));
    QCOMPARE(points.last(), QStringLiteral("499.0,0.0"));
}

void tst_WebServer::graphVars_withNoSamplesAreEmpty()
{
    // A daemon that has not sampled yet leaves the series empty — an empty variable
    // still substitutes, where a missing one would leave "[GraphDownload]" on the page.
    const auto vars = WebServer::graphVars({}, 100, 100, 500, 500, 120);

    QVERIFY(vars.contains(QStringLiteral("GraphDownload")));
    QVERIFY(vars.value(QStringLiteral("GraphDownload")).isEmpty());
    QVERIFY(vars.value(QStringLiteral("GraphDownloadPts")).isEmpty());
    QCOMPARE(vars.value(QStringLiteral("MaxDownload")), QStringLiteral("100"));
}

// ---------------------------------------------------------------------------
// Incoming folder browsing
//
// These three routes are what the GUI opens instead of the OS file manager when
// its core runs on another machine. They authenticate with the stream token, not
// with the API key or a web-UI session, so every case below deliberately sends
// no X-Api-Key.
// ---------------------------------------------------------------------------

void tst_WebServer::buildIncomingTree()
{
    m_incoming = std::make_unique<QTemporaryDir>();
    QVERIFY(m_incoming->isValid());

    const QDir root(m_incoming->path());
    QVERIFY(root.mkpath(QStringLiteral("Season 1")));

    const auto write = [&root](const QString& rel, const QByteArray& data) {
        QFile f(root.filePath(rel));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(data), qint64(data.size()));
    };

    write(QStringLiteral("Season 1/episode.txt"), QByteArrayLiteral("nested"));
    // Both carry the signature their extension requires. They used to be stubs
    // reading "not really an mp4", which the container check quite rightly began
    // reporting as fakes — an honest name is what the tests around them mean.
    static const char kMp4Stub[] = "\x00\x00\x00\x18" "ftypisom\x00\x00\x02\x00";
    static const char kMkvStub[] = "\x1A\x45\xDF\xA3\x01\x00\x00\x00"
                                   "\x00\x00\x00\x23";
    write(QStringLiteral("clip.mp4"), QByteArray(kMp4Stub, 16));
    write(QStringLiteral("movie.mkv"), QByteArray(kMkvStub, 12));
    write(QStringLiteral("notes.txt"), QByteArrayLiteral("plain"));

    // Three names to hold the container check to. Written as sized QByteArrays
    // because the signatures carry NUL bytes, which QByteArrayLiteral truncates.
    static const char kAsfMagic[] = "\x30\x26\xB2\x75\x8E\x66\xCF\x11"
                                    "\xA6\xD9\x00\xAA\x00\x62\xCE\x6C";
    static const char kMp4Magic[] = "\x00\x00\x00\x18" "ftypmp42\x00\x00\x00\x00";
    // The first twelve bytes of the real 529 MB fake that prompted this: random
    // padding whose first two bytes land on an MPEG frame sync by chance, which
    // is exactly how file(1) gets talked into calling it a 32 kbps MP3. Nothing
    // may identify this as audio — the only true statement about it is that it
    // is not the ASF a .wmv has to be.
    static const char kJunk[]     = "\xFF\xFB\x10\xC0\x0B\x0A\x07\x05"
                                    "\x00\x07\x07\x0A";

    write(QStringLiteral("real.wmv"), QByteArray(kAsfMagic, 16));
    write(QStringLiteral("fake.wmv"), QByteArray(kJunk, 12));
    write(QStringLiteral("mislabelled.avi"), QByteArray(kMp4Magic, 16));

    // Larger than kPreviewChunkBytes, so a download served through the preview
    // path — which caps its body at 4 MiB — fails this fixture instead of
    // quietly handing browsers a truncated file.
    m_bigFileBytes.resize(5 * 1024 * 1024);
    for (qsizetype i = 0; i < m_bigFileBytes.size(); ++i)
        m_bigFileBytes[i] = char(i * 31 + (i >> 11));
    write(QStringLiteral("big.bin"), m_bigFileBytes);

    // A symlink out of the tree. Nothing but canonicalisation catches this one.
    // Where the OS refuses the link (Windows without Developer Mode) the name simply
    // does not exist, which is the same 404.
#ifdef Q_OS_WIN
    const QString outside = QCoreApplication::applicationFilePath();   // no /etc/hosts here
#else
    const QString outside = QStringLiteral("/etc/hosts");
#endif
    eMule::testing::makeSymlink(outside, root.filePath(QStringLiteral("escape.txt")));

    m_preferences->setIncomingDir(m_incoming->path());
}

QString tst_WebServer::incomingUrl(const QString& path, const QString& key,
                                   const QString& value) const
{
    QString url = path + QStringLiteral("?token=") + m_webServer->streamToken();
    if (!key.isEmpty()) {
        url += QLatin1Char('&') + key + QLatin1Char('=')
             + QString::fromLatin1(QUrl::toPercentEncoding(value));
    }
    return url;
}

void tst_WebServer::incomingRejectsAMissingOrWrongStreamToken()
{
    for (const QString& path : {QStringLiteral("/api/v1/incoming"),
                                QStringLiteral("/api/v1/incoming/stream?file=notes.txt"),
                                QStringLiteral("/api/v1/incoming/download?file=notes.txt")}) {
        QCOMPARE(sendRanged(path, {}).statusCode, 401);

        const QString sep = path.contains(QLatin1Char('?')) ? QStringLiteral("&")
                                                            : QStringLiteral("?");
        const auto wrong = sendRanged(path + sep + QStringLiteral("token=not-the-token"), {});
        QCOMPARE(wrong.statusCode, 401);
        // A 401 must not hand back the value it just rejected a guess against.
        QVERIFY(!wrong.rawBody.contains(m_webServer->streamToken().toUtf8()));
    }
}

void tst_WebServer::incomingListingShowsFilesAndFolders()
{
    const auto root = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming")), {});
    QCOMPARE(root.statusCode, 200);
    QVERIFY(root.headers.value(QStringLiteral("content-type")).startsWith(QStringLiteral("text/html")));

    const QString html = QString::fromUtf8(root.rawBody);
    QVERIFY(html.contains(QStringLiteral("Season 1")));
    QVERIFY(html.contains(QStringLiteral("notes.txt")));
    QVERIFY(html.contains(QStringLiteral("5.00 MB")));      // big.bin, humanised

    // A folder navigates; it is never offered as a download.
    QVERIFY(html.contains(QStringLiteral("path=Season%201")));

    // Video and audio get a second link, and it is the player page whether or
    // not a browser can decode the container. The listing never hands out the
    // raw byte URL: clicking that on a .mkv downloads the file instead of
    // playing it, which is not what a link in a page should do.
    QVERIFY(html.contains(QStringLiteral(">Play<")));
    QVERIFY(html.contains(QStringLiteral("play=clip.mp4")));
    QVERIFY(!html.contains(QStringLiteral(">Stream<")));
    QVERIFY(!html.contains(QStringLiteral("incoming/stream")));
    // &amp;, not &: the href is HTML-escaped, which is what keeps a release name
    // containing an ampersand from ending the attribute early.
    QVERIFY(html.contains(QStringLiteral("\"incoming?token=%1&amp;play=movie.mkv")
                              .arg(m_webServer->streamToken())));

    // A plain file has exactly one action.
    QVERIFY(html.contains(QStringLiteral("file=notes.txt")));
    QVERIFY(!html.contains(QStringLiteral("play=notes.txt")));

    // Descending works, and the subfolder offers a way back up.
    const auto sub = sendRanged(
        incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("path"),
                    QStringLiteral("Season 1")), {});
    QCOMPARE(sub.statusCode, 200);
    const QString subHtml = QString::fromUtf8(sub.rawBody);
    QVERIFY(subHtml.contains(QStringLiteral("episode.txt")));
    QVERIFY(subHtml.contains(QStringLiteral("../")));
}

void tst_WebServer::theTemplateRowsAskForPerFileIcons()
{
    // Guards the half the sprite-token test cannot see: that the template still
    // asks for the keys the builders set. A key renamed on one side only leaves
    // a literal "[DownloadFileType]" in the page, which no sprite check notices.
    // It does not prove the builders fill them -- buildTransferPage needs a
    // logged-in session to render, which is a much heavier fixture.
    QFile tmpl(eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"));
    QVERIFY(tmpl.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(tmpl.readAll());

    const auto section = [&text](const QString& name) { return templateSection(text, name); };

    const QString down = section(QStringLiteral("TRANSFER_DOWN_LINE"));
    const QString shared = section(QStringLiteral("SHARED_LINE"));
    QVERIFY(!down.isEmpty());
    QVERIFY(!shared.isEmpty());

    for (const QString& key : {QStringLiteral("icon-filetype_[DownloadFileType]"),
                               QStringLiteral("icon-rating_[DownloadFake]"),
                               QStringLiteral("icon-is_[DownloadCommentIcon]"),
                               QStringLiteral("icon-rating_[DownloadRating]")}) {
        QVERIFY2(down.contains(key), qPrintable(key));
    }
    for (const QString& key : {QStringLiteral("icon-filetype_[SharedFileType]"),
                               // The shared rows used to be the one list with no
                               // fake mark, so a file kept its red exclamation only
                               // until it finished downloading.
                               QStringLiteral("icon-rating_[SharedFake]"),
                               QStringLiteral("icon-is_[SharedCommentIcon]"),
                               QStringLiteral("icon-rating_[SharedRating]")}) {
        QVERIFY2(shared.contains(key), qPrintable(key));
    }

    // Every mark says what it means on hover. Without this the classic UI is the
    // one surface where an icon explains nothing — the Qt lists have tooltips and
    // the incoming listing has a title.
    for (const QString& key : {QStringLiteral("title=\"[DownloadFakeTitle]\""),
                               QStringLiteral("title=\"[DownloadRatingTitle]\"")}) {
        QVERIFY2(down.contains(key), qPrintable(key));
    }
    for (const QString& key : {QStringLiteral("title=\"[SharedFakeTitle]\""),
                               QStringLiteral("title=\"[SharedRatingTitle]\"")}) {
        QVERIFY2(shared.contains(key), qPrintable(key));
    }

    // The generic one-icon-fits-all sprite is gone from both rows. Leaving it in
    // would put two file icons side by side rather than replacing it.
    QVERIFY(!down.contains(QStringLiteral("icon-file\"")));
    QVERIFY(!shared.contains(QStringLiteral("icon-file\"")));

    // The new stylesheet is actually linked, or every rating span renders blank.
    QVERIFY(text.contains(QStringLiteral("href=\"sprite-rating.css\"")));
}

void tst_WebServer::theTemplateLeavesSizeAndRateUnitsToTheValue()
{
    // The builders fill these through formatByteSize/formatByteRate, which carry
    // their own unit (MFC CastItoXBytes). A unit left in the template doubles it
    // — and "[DownloadSpeed] KB/s" was wrong outright: the value was bytes/s.
    QFile tmpl(eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"));
    QVERIFY(tmpl.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(tmpl.readAll());

    static const QRegularExpression doubled(QStringLiteral(
        "\\[(DownloadFileSize|DownloadCompleted|DownloadSpeed|TotalUpTransferred|"
        "TotalUpSpeed|SharedFileSize|SharedTransferred|SessionReceived|SessionSent|UsenetSize|UsenetSpeed|UsenetRemaining|UsenetFileSize)\\]"
        "\\s*(bytes|[KMGT]?B(/s)?)\\b"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch m = doubled.match(text);
    QVERIFY2(!m.hasMatch(), qPrintable(m.captured(0)));

    // And the values themselves are still asked for.
    for (const QString& key : {QStringLiteral("[DownloadSpeed]"),
                               QStringLiteral("[TotalUpSpeed]"),
                               QStringLiteral("[SessionReceived]")}) {
        QVERIFY2(text.contains(key), qPrintable(key));
    }
}

void tst_WebServer::everySpriteTokenTheTemplateAsksForExists()
{
    // The template composes a class name from a prefix it hardcodes and a token
    // the C++ supplies -- "icon-filetype_" + "video". A token with no matching
    // rule renders as a blank gap with no error anywhere, which is how the
    // pre-existing icon-connected bug survived: the server rows have been asking
    // for a class sprites.css never defined. Check the whole surface here.
    QSet<QString> classes;
    for (const QString& sheet : {QStringLiteral("sprites.css"),
                                 QStringLiteral("sprite-rating.css")}) {
        QFile css(eMule::testing::projectDataDir() + QStringLiteral("/config/webserver/") + sheet);
        QVERIFY2(css.open(QIODevice::ReadOnly), qPrintable(sheet));
        const QString text = QString::fromUtf8(css.readAll());

        static const QRegularExpression rx(QStringLiteral("\\.icon-([A-Za-z0-9_]+)"));
        auto it = rx.globalMatch(text);
        while (it.hasNext())
            classes.insert(it.next().captured(1));
    }
    QVERIFY(!classes.isEmpty());

    QStringList wanted;
    // webFileTypeToken() -- every branch of it, ED2KFileType::Image included,
    // which maps to "picture" rather than the obvious "image".
    for (const QString& t : {QStringLiteral("audio"), QStringLiteral("video"),
                             QStringLiteral("picture"), QStringLiteral("program"),
                             QStringLiteral("document"), QStringLiteral("archive"),
                             QStringLiteral("cdimage"), QStringLiteral("emulecollection"),
                             QStringLiteral("other")}) {
        wanted << QStringLiteral("filetype_") + t;
    }
    // webCommentToken(), composed by the template as is_<token>. All three must
    // be 16px wide or the filename jumps between rows -- is_halfnone is 8px, so
    // the blank is is_none.
    for (const QString& t : {QStringLiteral("halfcmtgood"), QStringLiteral("halfcmtbad"),
                             QStringLiteral("none")}) {
        wanted << QStringLiteral("is_") + t;
    }
    // webRatingToken() plus the fake mark. "none" is the common row, so a
    // missing blank would put a gap on almost every line.
    for (const QString& t : {QStringLiteral("none"), QStringLiteral("0"), QStringLiteral("1"),
                             QStringLiteral("2"), QStringLiteral("3"), QStringLiteral("4"),
                             QStringLiteral("5"), QStringLiteral("search"),
                             QStringLiteral("fake")}) {
        wanted << QStringLiteral("rating_") + t;
    }

    // The Usenet page: its tab, the status marks it borrows from Transfer, and
    // the toolbar and menu icons its script composes.
    for (const QString& t : {QStringLiteral("h_usenet"), QStringLiteral("t_downloading"),
                             QStringLiteral("t_paused"), QStringLiteral("t_complete"),
                             QStringLiteral("t_error"), QStringLiteral("t_completing"),
                             QStringLiteral("t_connecting"), QStringLiteral("t_waiting"),
                             QStringLiteral("l_add"), QStringLiteral("l_pause"),
                             QStringLiteral("l_resume"), QStringLiteral("l_remove"),
                             QStringLiteral("l_cancel"), QStringLiteral("l_info"),
                             QStringLiteral("l_category"), QStringLiteral("l_options"),
                             QStringLiteral("l_search"), QStringLiteral("l_shared"),
                             QStringLiteral("l_ed2klink"), QStringLiteral("l_close"),
                             QStringLiteral("l_none"), QStringLiteral("high"), QStringLiteral("low"),
                             QStringLiteral("filetype_video"), QStringLiteral("filetype_other")}) {
        wanted << t;
    }

    for (const QString& cls : wanted) {
        QVERIFY2(classes.contains(cls),
                 qPrintable(QStringLiteral("no .icon-%1 rule in any stylesheet").arg(cls)));
    }
}

void tst_WebServer::incomingListingMarksTheFilesThatAreNotWhatTheyClaim()
{
    const auto root = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming")), {});
    QCOMPARE(root.statusCode, 200);
    const QString html = QString::fromUtf8(root.rawBody);

    // One marker per suspect row. Finding this out only after clicking Play and
    // watching a black rectangle is how the original bug got reported.
    //
    // This is the fallback mark, drawn in the page's own CSS: the fixture's config
    // dir has no sprite sheet to inline. The sheet case is the next test.
    // The fake is red; the MP4 named .avi is still video, so only the yellow one.
    QCOMPARE(html.count(QStringLiteral("class=\"bad\"")), 1);
    QCOMPARE(html.count(QStringLiteral("class=\"bad warn\"")), 1);

    // Each marker says which kind of wrong it is, because the two call for
    // different reactions: a misnamed container still plays, a fake never will.
    QVERIFY(html.contains(QStringLiteral("the contents are MP4")));
    QVERIFY(html.contains(QStringLiteral("matches no media container we recognise")));

    // The marker sits in front of the name it belongs to.
    QVERIFY(html.contains(QStringLiteral("!</span>fake.wmv")));
    QVERIFY(html.contains(QStringLiteral("!</span>mislabelled.avi")));

    // Nothing else is marked. real.wmv is a genuine ASF, clip.mp4 a genuine MP4,
    // and notes.txt an extension we make no promise about at all — a red mark on
    // any of those would be worse than no mark at all.
    for (const QString& honest : {QStringLiteral("real.wmv"), QStringLiteral("clip.mp4"),
                                  QStringLiteral("movie.mkv"), QStringLiteral("notes.txt")}) {
        QVERIFY2(!html.contains(QStringLiteral("!</span>") + honest),
                 qPrintable(QStringLiteral("marked an honest file: %1").arg(honest)));
    }
}

void tst_WebServer::incomingListingDrawsTheSameMarksAsEveryOtherList()
{
    // With the sprite sheet reachable the listing stops drawing its own red circle
    // and uses the art every other list uses. It cannot *link* the sheet — the
    // static asset route only exists while the web UI is on, and this page is
    // reachable on a stream token with it off — so it carries it inline instead.
    QTemporaryDir configDir;
    QVERIFY(configDir.isValid());
    QVERIFY(QDir().mkpath(configDir.filePath(QStringLiteral("webserver"))));
    QVERIFY(QFile::copy(QStringLiteral(EMULE_STRINGIFY(EMULE_PROJECT_DATA_DIR)
                                       "/config/webserver/sprite-rating.png"),
                        configDir.filePath(QStringLiteral("webserver/sprite-rating.png"))));

    // The share knows one of the incoming files and has a rating for it, so the row
    // gets both marks — the fake mark from its bytes, the rating from other users.
    auto* known = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x5A, 16);
    known->setFileHash(hash);
    known->setFileName(QStringLiteral("fake.wmv"));
    known->setFilePath(QDir(m_incoming->path()).filePath(QStringLiteral("fake.wmv")));
    known->setFileSize(12);
    known->setUserRating(4);   // Good
    m_knownFiles->safeAddKFile(known);
    QVERIFY(m_sharedFiles->safeAddKFile(known));

    const QString savedConfigDir = m_preferences->configDir();
    const bool savedIndicate = m_preferences->indicateRatings();
    m_preferences->setConfigDir(configDir.path());
    m_preferences->setIndicateRatings(true);

    auto server = startServer(/*webUiEnabled*/ false, /*restApiEnabled*/ true);
    QVERIFY(server->isRunning());
    const QString html = rawGetBody(server->port(),
                                    QStringLiteral("/api/v1/incoming?token=")
                                        + server->streamToken());
    server->stop();

    m_preferences->setConfigDir(savedConfigDir);
    m_preferences->setIndicateRatings(savedIndicate);
    m_sharedFiles->removeFile(known);

    // The sheet rides along once, as a data: URI — not one request per icon, and no
    // request at all to a route that may not be registered.
    QCOMPARE(html.count(QStringLiteral("data:image/png;base64,")), 1);

    // Cell 8 is rating_fake, the RatingBad art the Qt lists and the web UI draw.
    // The CSS-drawn fallback circle is gone now that there is a real sheet.
    QVERIFY(html.contains(QStringLiteral("class=\"rm rm8\"")));
    QVERIFY(!html.contains(QStringLiteral("class=\"bad\"")));
    QVERIFY(html.contains(QStringLiteral("very likely a fake")));

    // ...and cell 5 is rating_4, "Good" — the half of the marks this page never had.
    QVERIFY(html.contains(QStringLiteral("class=\"rm rm5\"")));
    QVERIFY(html.contains(QStringLiteral("Rating: Good")));
}

void tst_WebServer::incomingDetectsAFileWhoseBytesContradictItsName()
{
    const auto typeOf = [this](const QString& file) {
        const auto resp = sendRanged(
            incomingUrl(QStringLiteral("/api/v1/incoming/stream"),
                        QStringLiteral("file"), file), {});
        return resp.headers.value(QStringLiteral("content-type"));
    };

    // Knowing a file is not what it claims is not the same as knowing what it
    // is. This one carries no signature we recognise, so the type stays the one
    // its name implies — guessing "audio/mpeg" off a chance frame sync would
    // just swap one wrong answer for another.
    QCOMPARE(typeOf(QStringLiteral("fake.wmv")), QStringLiteral("video/x-ms-wmv"));

    // When the real container *is* identified, serving it is what makes the file
    // play at all, so the override still happens.
    QCOMPARE(typeOf(QStringLiteral("mislabelled.avi")), QStringLiteral("video/mp4"));

    // The honest .wmv keeps the extension's type. This is the assertion that
    // stops anyone "improving" the route into content-based detection for every
    // file: QMimeDatabase would call this video/x-ms-asf and, worse, demote
    // every real .mp4 to video/quicktime, which some browsers refuse to play.
    QCOMPARE(typeOf(QStringLiteral("real.wmv")), QStringLiteral("video/x-ms-wmv"));

    // And nothing fires on an extension we hold no promise over.
    QCOMPARE(typeOf(QStringLiteral("notes.txt")), QStringLiteral("text/plain"));
    QCOMPARE(typeOf(QStringLiteral("clip.mp4")), QStringLiteral("video/mp4"));

    const auto playerFor = [this](const QString& file) {
        const auto resp = sendRanged(
            incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("play"), file), {});
        return QString::fromUtf8(resp.rawBody);
    };

    // The page says the file is a fake rather than blaming the browser. That
    // difference is the whole point: the old wording sent someone to VLC, where
    // it also played nothing, so the trip was wasted twice.
    const QString fake = playerFor(QStringLiteral("fake.wmv"));
    QVERIFY(fake.contains(QStringLiteral("fake or a corrupt download")));
    QVERIFY(fake.contains(QStringLiteral("ASF")));
    QVERIFY(!fake.contains(QStringLiteral("cannot decode")));
    // And it does not go on to recommend the player it just ruled out.
    QVERIFY(!fake.contains(QStringLiteral("Open this URL in VLC")));

    // A container we did identify is named, and gets the element its real
    // content can use.
    const QString wrong = playerFor(QStringLiteral("mislabelled.avi"));
    QVERIFY(wrong.contains(QStringLiteral("contents are <strong>MP4</strong>")));
    QVERIFY(wrong.contains(QStringLiteral("<video controls autoplay")));
    QVERIFY(!wrong.contains(QStringLiteral("fake or a corrupt download")));

    // The honest .wmv gets the other notice: the container is real, the browser
    // just has no decoder for it, and there VLC genuinely is the answer.
    const QString real = playerFor(QStringLiteral("real.wmv"));
    QVERIFY(real.contains(QStringLiteral("cannot decode")));
    QVERIFY(real.contains(QStringLiteral("Open this URL in VLC")));
    QVERIFY(!real.contains(QStringLiteral("fake or a corrupt download")));
}

// usenetDownloadDir outside incoming: browsable as "!u", listed at the root
void tst_WebServer::incomingListsTheUsenetFolderAsItsOwnRoot()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString before = m_preferences->usenetDownloadDir();
    const auto restore = qScopeGuard([&] { m_preferences->setUsenetDownloadDir(before); });

    m_preferences->setUsenetDownloadDir({});
    QCOMPARE(sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("path"),
                                    QStringLiteral("!u")), {}).statusCode, 404);

    QFile f(dir.filePath(QStringLiteral("release.mkv")));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("x");
    f.close();
    m_preferences->setUsenetDownloadDir(dir.path());
    QCOMPARE(m_preferences->usenetDownloadDir(), dir.path());

    const auto root = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming")), {});
    QCOMPARE(root.statusCode, 200);
    QVERIFY2(QString::fromUtf8(root.rawBody).contains(QStringLiteral(">Usenet/<")), root.rawBody.constData());

    const auto un = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("path"),
                                           QStringLiteral("!u")), {});
    QCOMPARE(un.statusCode, 200);
    QVERIFY(QString::fromUtf8(un.rawBody).contains(QStringLiteral("release.mkv")));

    const auto escape = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("path"),
                                               QStringLiteral("!u/../")), {});
    QVERIFY(escape.statusCode == 404 || escape.statusCode == 400);
}

void tst_WebServer::incomingRefusesToEscapeTheIncomingDir()
{
    const QStringList escapes = {
        QStringLiteral("../"),
        QStringLiteral("../../etc/passwd"),
        QStringLiteral("..\\..\\windows\\win.ini"),
        QStringLiteral("Season 1/../../etc/passwd"),
        QStringLiteral("/etc/passwd"),
        QStringLiteral("escape.txt"),          // a symlink pointing out of the tree
    };

    for (const QString& rel : escapes) {
        const auto listing = sendRanged(
            incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("path"), rel), {});
        QVERIFY2(listing.statusCode == 404 || listing.statusCode == 400,
                 qPrintable(QStringLiteral("listing served %1 for %2")
                                .arg(listing.statusCode).arg(rel)));

        for (const QString& route : {QStringLiteral("/api/v1/incoming/stream"),
                                     QStringLiteral("/api/v1/incoming/download")}) {
            const auto bytes = sendRanged(
                incomingUrl(route, QStringLiteral("file"), rel), {});
            QCOMPARE(bytes.statusCode, 404);
            QVERIFY(!bytes.rawBody.contains(QByteArrayLiteral("root:")));
        }
    }
}

// Keys, tokens and passwords, also when a download folder was pointed at them
void tst_WebServer::incomingNeverServesTheConfigFolder()
{
    QTemporaryDir top;
    const QString config = top.filePath(QStringLiteral("cfg"));
    QVERIFY(QDir().mkpath(config + QStringLiteral("/Incoming")));
    for (const QString& path : QStringList{config + QStringLiteral("/preferences.yml"), config + QStringLiteral("/Incoming/a.txt"),
                                top.filePath(QStringLiteral("b.txt"))}) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("hello");
    }
    const QString savedConfig = m_preferences->configDir();
    const QString savedIncoming = m_preferences->incomingDir();
    const auto restore = qScopeGuard([&] {
        m_preferences->setConfigDir(savedConfig);
        m_preferences->setIncomingDir(savedIncoming);
    });
    m_preferences->setConfigDir(config);
    const auto file = [this](const QString& route, const QString& rel) {
        return sendRanged(incomingUrl(route, QStringLiteral("file"), rel), {}).statusCode;
    };
    const auto folder = [this](const QString& rel) {
        return sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("path"), rel), {}).statusCode;
    };
    const QString download = QStringLiteral("/api/v1/incoming/download");
    const QString stream = QStringLiteral("/api/v1/incoming/stream");

    m_preferences->setIncomingDir(config);   // the folder itself
    QCOMPARE(folder({}), 404);
    QCOMPARE(file(download, QStringLiteral("preferences.yml")), 404);
    QCOMPARE(file(stream, QStringLiteral("preferences.yml")), 404);

    m_preferences->setIncomingDir(top.path());   // a parent
    QCOMPARE(folder({}), 200);
    QCOMPARE(folder(QStringLiteral("cfg")), 404);
    QCOMPARE(file(download, QStringLiteral("cfg/preferences.yml")), 404);
    QCOMPARE(file(download, QStringLiteral("b.txt")), 200);

    m_preferences->setIncomingDir(config + QStringLiteral("/Incoming"));   // inside it (--config)
    QCOMPARE(folder({}), 200);
    QCOMPARE(file(download, QStringLiteral("a.txt")), 200);
}

void tst_WebServer::incomingDownloadSendsTheWholeFileAsAnAttachment()
{
    const auto resp = sendRanged(
        incomingUrl(QStringLiteral("/api/v1/incoming/download"), QStringLiteral("file"),
                    QStringLiteral("big.bin")), {});

    QCOMPARE(resp.statusCode, 200);
    // The whole file, not one preview window: this is the assertion that a
    // download routed through serveRange would fail.
    QCOMPARE(resp.rawBody.size(), m_bigFileBytes.size());
    QCOMPARE(resp.rawBody, m_bigFileBytes);

    const QString disposition = resp.headers.value(QStringLiteral("content-disposition"));
    QVERIFY2(disposition.startsWith(QStringLiteral("attachment")), qPrintable(disposition));
    QVERIFY(disposition.contains(QStringLiteral("big.bin")));
}

// A "%41" in a file name is the name, not an encoded "A" (L17)
void tst_WebServer::incomingLinksKeepAPercentInTheName()
{
    const QString name = QStringLiteral("100%41 x.txt");
    const QString path = QDir(m_incoming->path()).filePath(name);
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("percent");
    }
    const auto cleanup = qScopeGuard([&] { QFile::remove(path); });

    const auto listing = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming")), {});
    QCOMPARE(listing.statusCode, 200);
    const QString html = QString::fromUtf8(listing.rawBody);
    QVERIFY2(html.contains(QStringLiteral("file=100%2541%20x.txt")), qPrintable(html.left(4000)));

    const auto got = sendRanged(QStringLiteral("/api/v1/incoming/download?token=%1&file=100%2541%20x.txt")
                                    .arg(m_webServer->streamToken()), {});
    QCOMPARE(got.statusCode, 200);
    QCOMPARE(got.rawBody, QByteArrayLiteral("percent"));
}

// RFC 6266: quoted fallback without quotes, backslashes or line breaks, plus filename* (L20)
void tst_WebServer::contentDispositionQuotesTheName()
{
    const QString cd = WebServer::contentDisposition(u"attachment", QStringLiteral("a\"b\r\nSet-Cookie: x\\ \u00e9.txt"));
    QVERIFY2(cd.startsWith(QStringLiteral("attachment; filename=\"abSet-Cookie: x _.txt\"; filename*=UTF-8''")), qPrintable(cd));
    QVERIFY(!cd.contains(QLatin1Char('\r')) && !cd.contains(QLatin1Char('\n')));
    QVERIFY(cd.endsWith(QStringLiteral("a%22b%0D%0ASet-Cookie%3A%20x%5C%20%C3%A9.txt")));
    QCOMPARE(WebServer::contentDisposition(u"inline", QStringLiteral("big.bin")),
             QStringLiteral("inline; filename=\"big.bin\"; filename*=UTF-8''big.bin"));
}

void tst_WebServer::incomingStreamHonoursARangeRequest()
{
    const QString url = incomingUrl(QStringLiteral("/api/v1/incoming/stream"),
                                    QStringLiteral("file"), QStringLiteral("big.bin"));

    const auto ranged = sendRanged(url, QByteArrayLiteral("bytes=1000-1099"));
    QCOMPARE(ranged.statusCode, 206);
    QCOMPARE(ranged.rawBody, m_bigFileBytes.mid(1000, 100));
    QCOMPARE(ranged.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 1000-1099/%1").arg(m_bigFileBytes.size()));
    QCOMPARE(ranged.headers.value(QStringLiteral("accept-ranges")), QStringLiteral("bytes"));
    QVERIFY(ranged.headers.value(QStringLiteral("content-disposition"))
                .startsWith(QStringLiteral("inline")));

    // No Range asked for, so the whole representation comes back — a 200, not a
    // capped 206. Answering 206 here is what made a browser save a 4 MiB stub of
    // a 400 MB video and call it a download.
    const auto whole = sendRanged(url, {});
    QCOMPARE(whole.statusCode, 200);
    QCOMPARE(whole.rawBody.size(), m_bigFileBytes.size());
    QCOMPARE(whole.rawBody, m_bigFileBytes);
    QVERIFY(!whole.headers.contains(QStringLiteral("content-range")));
    QCOMPARE(whole.headers.value(QStringLiteral("content-length")),
             QString::number(m_bigFileBytes.size()));
    QCOMPARE(whole.headers.value(QStringLiteral("accept-ranges")), QStringLiteral("bytes"));
}

void tst_WebServer::incomingStreamServesABoundedRangeWithoutCapping()
{
    // Spans well past kPreviewChunkBytes. The preview path would have clamped
    // this to 4 MiB and said so in its Content-Range; a finished file on disk is
    // read straight off the device, so what was asked for is what arrives.
    const auto resp = sendRanged(
        incomingUrl(QStringLiteral("/api/v1/incoming/stream"), QStringLiteral("file"),
                    QStringLiteral("big.bin")),
        QByteArrayLiteral("bytes=100-4300000"));

    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.rawBody.size(), qsizetype(4300000 - 100 + 1));
    QCOMPARE(resp.rawBody, m_bigFileBytes.mid(100, 4300000 - 100 + 1));
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 100-4300000/%1").arg(m_bigFileBytes.size()));

    // An open-ended range runs to the end of the file, for the same reason.
    const auto open = sendRanged(
        incomingUrl(QStringLiteral("/api/v1/incoming/stream"), QStringLiteral("file"),
                    QStringLiteral("big.bin")),
        QByteArrayLiteral("bytes=4194304-"));
    QCOMPARE(open.statusCode, 206);
    QCOMPARE(open.rawBody, m_bigFileBytes.mid(4194304));
    QCOMPARE(open.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes 4194304-%1/%2")
                 .arg(m_bigFileBytes.size() - 1).arg(m_bigFileBytes.size()));
}

void tst_WebServer::incomingStreamServesASuffixRange()
{
    const auto resp = sendRanged(incomingUrl(QStringLiteral("/api/v1/incoming/stream"),
                                             QStringLiteral("file"), QStringLiteral("big.bin")),
                                 QByteArrayLiteral("bytes=-500"));
    const qint64 size = m_bigFileBytes.size();
    QCOMPARE(resp.statusCode, 206);
    QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
             QStringLiteral("bytes %1-%2/%3").arg(size - 500).arg(size - 1).arg(size));
    QCOMPARE(resp.rawBody, m_bigFileBytes.last(500));
}

void tst_WebServer::incomingStreamRejectsARangeItCannotSatisfy()
{
    const QString url = incomingUrl(QStringLiteral("/api/v1/incoming/stream"),
                                    QStringLiteral("file"), QStringLiteral("big.bin"));

    for (const QByteArray& range : {QByteArrayLiteral("bytes=5242880-"),   // == file size
                                    QByteArrayLiteral("bytes=abc"),        // malformed
                                    QByteArrayLiteral("bytes=0-1,5-6"),    // several
                                    QByteArrayLiteral("bytes=18446744073709551616-"),  // over 64 bits
                                    QByteArrayLiteral("bytes=-0")}) {      // the last no bytes
        const auto resp = sendRanged(url, range);
        QVERIFY2(resp.statusCode == 416,
                 qPrintable(QStringLiteral("served %1 for Range: %2")
                                .arg(resp.statusCode).arg(QString::fromLatin1(range))));
        QCOMPARE(resp.headers.value(QStringLiteral("content-range")),
                 QStringLiteral("bytes */%1").arg(m_bigFileBytes.size()));
    }
}

void tst_WebServer::incomingPlayerWarnsAboutAnUnplayableContainer()
{
    const auto unplayable = sendRanged(
        incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("play"),
                    QStringLiteral("movie.mkv")), {});
    QCOMPARE(unplayable.statusCode, 200);
    const QString mkv = QString::fromUtf8(unplayable.rawBody);

    // The player is offered either way — browsers differ — but a container none
    // of them decode gets an explanation and the URL an external player wants,
    // instead of a black box with no error on it.
    QVERIFY(mkv.contains(QStringLiteral("<video controls autoplay")));
    QVERIFY(mkv.contains(QStringLiteral("cannot decode")));
    QVERIFY(mkv.contains(QStringLiteral(".mkv")));
    QVERIFY(mkv.contains(QStringLiteral("\"incoming/stream?token=%1&amp;file=movie.mkv")
                             .arg(m_webServer->streamToken())));

    const auto playable = sendRanged(
        incomingUrl(QStringLiteral("/api/v1/incoming"), QStringLiteral("play"),
                    QStringLiteral("clip.mp4")), {});
    QCOMPARE(playable.statusCode, 200);
    const QString mp4 = QString::fromUtf8(playable.rawBody);
    QVERIFY(mp4.contains(QStringLiteral("<video controls autoplay")));
    QVERIFY(!mp4.contains(QStringLiteral("cannot decode")));

    // Both pages still offer the download, whatever the container.
    QVERIFY(mkv.contains(QStringLiteral("Download this file")));
    QVERIFY(mp4.contains(QStringLiteral("Download this file")));
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

void tst_WebServer::aCustomTemplateOverridesAssetsOneFileAtATime()
{
    // The point of the feature: a theme ships only what it changes. Before this,
    // m_webDataDir was set from configDir before templatePath was even read, so a
    // custom template could never supply an asset at all.
    eMule::testing::TempDir cfgDir;
    eMule::testing::TempDir themeDir;

    const QString shippedDir = cfgDir.filePath(QStringLiteral("webserver"));
    QVERIFY(QDir().mkpath(shippedDir));
    const auto write = [](const QString& path, const QByteArray& body) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(body), qint64(body.size()));
    };
    write(shippedDir + QStringLiteral("/sprites.css"), QByteArrayLiteral("SHIPPED"));
    write(shippedDir + QStringLiteral("/sprite-progress.png"), QByteArrayLiteral("SHIPPED-PNG"));

    // Theme overrides sprites.css and nothing else.
    const QString tmpl = themeDir.filePath(QStringLiteral("theme.tmpl"));
    write(tmpl, QByteArrayLiteral("<--TMPL_VERSION-->1<--TMPL_VERSION_END-->"));
    write(themeDir.filePath(QStringLiteral("sprites.css")), QByteArrayLiteral("THEMED"));

    const QString prevCfg = m_preferences->configDir();
    m_preferences->setConfigDir(cfgDir.path());

    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false, tmpl);
    QVERIFY(server->isRunning());
    const uint16 p = server->port();

    // Overridden by the theme...
    QCOMPARE(rawGetBody(p, QStringLiteral("/sprites.css")).trimmed(), QStringLiteral("THEMED"));
    // ...while everything it did not ship still comes from the seeded assets.
    QCOMPARE(rawGetBody(p, QStringLiteral("/sprite-progress.png")).trimmed(),
             QStringLiteral("SHIPPED-PNG"));

    // Traversal: "..css" ends in .css so it clears the route allowlist, and it
    // contains ".." so the old substring guard was the only thing stopping it.
    QCOMPARE(rawGetStatus(p, QStringLiteral("/..css"), /*withKey*/ false), 404);

    // A symlink out of the theme dir must fail containment, not follow.
    const QString secret = cfgDir.filePath(QStringLiteral("secret.css"));
    write(secret, QByteArrayLiteral("SECRET"));
    if (eMule::testing::makeSymlink(secret, themeDir.filePath(QStringLiteral("leak.css"))))
        QCOMPARE(rawGetStatus(p, QStringLiteral("/leak.css"), /*withKey*/ false), 404);

    server->stop();
    m_preferences->setConfigDir(prevCfg);
}

void tst_WebServer::assetsComeFromTheBundleWhenConfigIsEmpty()
{
    // #88: config/webserver holds only overrides; the shipped files are served from
    // the program folder
    eMule::testing::TempDir cfgDir;
    eMule::testing::TempDir bundleDir;
    QVERIFY(QDir().mkpath(bundleDir.filePath(QStringLiteral("webserver"))));
    {
        QFile f(bundleDir.filePath(QStringLiteral("webserver/sprites.css")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("BUNDLED");
    }
    const QString prevCfg = m_preferences->configDir();
    m_preferences->setConfigDir(cfgDir.path());

    auto server = startServer(true, false, {}, [&](WebServer& ws, WebServerConfig&) { ws.setBundleDir(bundleDir.path()); });
    QCOMPARE(rawGetBody(server->port(), QStringLiteral("/sprites.css")).trimmed(), QStringLiteral("BUNDLED"));
    QCOMPARE(rawGetStatus(server->port(), QStringLiteral("/missing.css"), false), 404);
    // traversal out of the bundle root fails like for the other roots
    QCOMPARE(rawGetStatus(server->port(), QStringLiteral("/..css"), false), 404);

    server->stop();
    m_preferences->setConfigDir(prevCfg);
}

void tst_WebServer::aConfigFileOverridesTheBundledAsset()
{
    eMule::testing::TempDir cfgDir;
    eMule::testing::TempDir bundleDir;
    const auto write = [](const QString& path, const QByteArray& body) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(body);
    };
    write(bundleDir.filePath(QStringLiteral("webserver/sprites.css")), "BUNDLED");
    write(bundleDir.filePath(QStringLiteral("webserver/favicon.ico")), "BUNDLED-ICO");
    write(cfgDir.filePath(QStringLiteral("webserver/sprites.css")), "MINE");
    const QString prevCfg = m_preferences->configDir();
    m_preferences->setConfigDir(cfgDir.path());

    auto server = startServer(true, false, {}, [&](WebServer& ws, WebServerConfig&) { ws.setBundleDir(bundleDir.path()); });
    // the user's copy wins; what it does not override still comes from the bundle
    QCOMPARE(rawGetBody(server->port(), QStringLiteral("/sprites.css")).trimmed(), QStringLiteral("MINE"));
    QCOMPARE(rawGetBody(server->port(), QStringLiteral("/favicon.ico")).trimmed(), QStringLiteral("BUNDLED-ICO"));

    // deleting the override brings the shipped one back
    QVERIFY(QFile::remove(cfgDir.filePath(QStringLiteral("webserver/sprites.css"))));
    QCOMPARE(rawGetBody(server->port(), QStringLiteral("/sprites.css")).trimmed(), QStringLiteral("BUNDLED"));

    server->stop();
    m_preferences->setConfigDir(prevCfg);
}

void tst_WebServer::swaggerIsServedFromTheBundle()
{
    eMule::testing::TempDir cfgDir;
    eMule::testing::TempDir bundleDir;
    QVERIFY(QDir().mkpath(bundleDir.filePath(QStringLiteral("webserver"))));
    {
        QFile f(bundleDir.filePath(QStringLiteral("webserver/swagger-ui.css")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("/* swagger css */");
    }
    Preferences prefs;
    prefs.setConfigDir(cfgDir.path());
    auto server = startServer(false, true, {}, [&](WebServer& ws, WebServerConfig&) {
        ws.setPreferences(&prefs);
        ws.setBundleDir(bundleDir.path());
    });
    const Response r = sendRaw(server->port(), "GET", QStringLiteral("/api/v1/docs/swagger-ui.css"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.rawBody, QByteArrayLiteral("/* swagger css */"));
    server->stop();
}

void tst_WebServer::templateFallsBackToTheBundle()
{
    // no config/eMule.tmpl and no custom template: the shipped one
    eMule::testing::TempDir cfgDir;
    const QString prevCfg = m_preferences->configDir();
    m_preferences->setConfigDir(cfgDir.path());

    auto bare = startServer(true, false);
    const QString without = rawGetBody(bare->port(), QStringLiteral("/"));
    bare->stop();
    QVERIFY(!without.contains(QStringLiteral("name=\"p\"")));

    auto server = startServer(true, false, {}, [](WebServer& ws, WebServerConfig&) {
        ws.setBundleDir(eMule::testing::projectDataDir() + QStringLiteral("/config"));
    });
    QVERIFY(rawGetBody(server->port(), QStringLiteral("/")).contains(QStringLiteral("name=\"p\"")));   // the login form
    server->stop();
    m_preferences->setConfigDir(prevCfg);
}

// ---------------------------------------------------------------------------
// Usenet — the web page and the REST API
// ---------------------------------------------------------------------------

tst_WebServer::Response tst_WebServer::sendRaw(uint16 port, const QByteArray& method,
                                               const QString& path, const QByteArray& body,
                                               const QByteArray& contentType,
                                               const QList<std::pair<QByteArray, QByteArray>>& headers)
{
    QNetworkRequest req = sessionRequest(port, path);
    if (!contentType.isEmpty())
        req.setHeader(QNetworkRequest::ContentTypeHeader, contentType);
    for (const auto& [key, value] : headers)
        req.setRawHeader(key, value);

    QNetworkReply* reply = method == QByteArrayLiteral("GET")
                               ? m_nam.get(req)
                               : m_nam.sendCustomRequest(req, method, body);
    if (!reply->isFinished()) {
        QEventLoop loop;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QTimer::singleShot(5000, &loop, &QEventLoop::quit);
        loop.exec();
    }

    Response resp;
    resp.statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    resp.rawBody = reply->readAll();
    resp.json = QJsonDocument::fromJson(resp.rawBody);
    for (const auto& header : reply->rawHeaderList())
        resp.headers[QString::fromUtf8(header).toLower()] = QString::fromUtf8(reply->rawHeader(header));
    reply->deleteLater();
    return resp;
}

std::unique_ptr<WebServer> tst_WebServer::startUsenetUi(UsenetWebBackend* backend)
{
    return startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false,
                       eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                       [backend](WebServer& server, WebServerConfig& config) {
        server.setUsenetBackend(backend);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
        config.guestEnabled = true;
        config.guestPasswordHash = sha256Hex(QStringLiteral("guest-pw"));
    });
}

QString tst_WebServer::webLogin(uint16 port, const QString& password)
{
    // The form posts to "/"; the answer is a redirect that sets the session cookie.
    const Response r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/"),
                               QByteArrayLiteral("p=") + QUrl::toPercentEncoding(password),
                               QByteArrayLiteral("application/x-www-form-urlencoded"));
    static const QRegularExpression rx(QStringLiteral("emuleqt_ses_\\d+=([0-9a-f]+)"));
    const QRegularExpressionMatch m = rx.match(r.headers.value(QStringLiteral("set-cookie")));
    return m.hasMatch() ? m.captured(1) : QString();
}

void tst_WebServer::usenetPageRendersTheQueueEscaped()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    QVERIFY(server->isRunning());
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(ses));

    // The tab exists and is the active one.
    QVERIFY(page.contains(QStringLiteral("nav-tab active\"><a href=\"?w=usenet\"")));
    QVERIFY(page.contains(QStringLiteral("icon-h_usenet")));

    // A name is data, not markup — and not a template key either: "[Session]"
    // must survive substitution rather than turn into the session id.
    QVERIFY(page.contains(QStringLiteral("&lt;b&gt;[Session]&lt;/b&gt; Movie")));
    QVERIFY(!page.contains(QStringLiteral("<b>[Session]")));
    QVERIFY(!page.contains(QStringLiteral("&lt;b&gt;") + ses));

    // Both releases, their files, and sizes that carry their own unit.
    QVERIFY(page.contains(QStringLiteral("data-id=\"item-a\"")));
    QVERIFY(page.contains(QStringLiteral("data-id=\"item-b\"")));
    QVERIFY(page.contains(QStringLiteral("Movie.par2")));
    QVERIFY(page.contains(formatByteSize(qint64(2000000))));
    QVERIFY(page.contains(QStringLiteral("un-item un-active")));

    // Every key filled, the menu container present, the stream token handed over.
    static const QRegularExpression leftover(QStringLiteral("\\[(Usenet[A-Za-z]*|SortMark_[a-z]+|StreamToken|IsAdmin)\\]"));
    const QRegularExpressionMatch m = leftover.match(page);
    QVERIFY2(!m.hasMatch(), qPrintable(m.captured(0)));
    QVERIFY(page.contains(QStringLiteral("id=\"usenetmenu\"")));
    // A page token of its own, not the GUI's
    const QString pageToken = pageStreamToken(page);
    QVERIFY(!pageToken.isEmpty());
    QVERIFY(pageToken != server->streamToken());
    QCOMPARE(server->streamTokens().check(pageToken).value_or(QString()), QStringLiteral("web:") + ses);

    // The Qt window's summary, over every tab: one of two is active, half the bytes are in.
    QVERIFY(page.contains(QStringLiteral("2 download(s), 1 active — 50% complete")));

    server->stop();
}

void tst_WebServer::usenetListFragmentFiltersAndSorts()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    const QString base = QStringLiteral("/?ses=%1&w=usenet&part=list").arg(ses);
    const QString all = rawGetBody(port, base);
    QVERIFY(all.contains(QStringLiteral("<!--usenet-list-->")));
    QVERIFY(!all.contains(QStringLiteral("<html")));    // a fragment, not a page
    QVERIFY(all.contains(QStringLiteral("data-id=\"item-a\"")));
    QVERIFY(all.contains(QStringLiteral("data-id=\"item-b\"")));

    const QString cat2 = rawGetBody(port, base + QStringLiteral("&cat=2"));
    QVERIFY(cat2.contains(QStringLiteral("data-id=\"item-b\"")));
    QVERIFY(!cat2.contains(QStringLiteral("data-id=\"item-a\"")));

    const QString asc = rawGetBody(port, base + QStringLiteral("&sort=name&desc=0"));
    const QString desc = rawGetBody(port, base + QStringLiteral("&sort=name&desc=1"));
    QVERIFY(asc.indexOf(QStringLiteral("data-id=\"item-a\"")) < asc.indexOf(QStringLiteral("data-id=\"item-b\"")));
    QVERIFY(desc.indexOf(QStringLiteral("data-id=\"item-b\"")) < desc.indexOf(QStringLiteral("data-id=\"item-a\"")));
    QVERIFY(desc.contains(QStringLiteral("Name &#9660;")));

    // Most finished first, like the Qt model: Complete ranks above Downloading.
    const QString byStatus = rawGetBody(port, base + QStringLiteral("&sort=status"));
    QVERIFY(byStatus.indexOf(QStringLiteral("data-id=\"item-b\"")) < byStatus.indexOf(QStringLiteral("data-id=\"item-a\"")));

    // A finished release opens its payload from publishedFiles.
    QVERIFY(all.contains(QStringLiteral("data-open=\"Other.mkv\" data-play=\"1\" data-payload=\"1\"")));

    server->stop();
}

void tst_WebServer::usenetActionsNeedAnAdminSession()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));
    QVERIFY(!admin.isEmpty());
    QVERIFY(!guest.isEmpty());

    const QByteArray form("application/x-www-form-urlencoded");
    const auto post = [&](const QString& ses, const QByteArray& body) {
        return sendRaw(port, QByteArrayLiteral("POST"),
                       QStringLiteral("/usenet/action?ses=%1").arg(ses), body, form);
    };

    // The selection is repeated ids, and every one is acted on.
    Response r = post(admin, QByteArrayLiteral("op=pause&id=item-a&id=item-b"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("done")).toInt(), 2);
    QVERIFY(fake.calls.contains(QStringLiteral("pause:item-a")));
    QVERIFY(fake.calls.contains(QStringLiteral("pause:item-b")));

    // A passphrase is opaque: percent-encoded '+', '&' and spaces arrive intact,
    // and a form's literal '+' still means a space.
    r = post(admin, QByteArrayLiteral("op=password&id=item-a&v=") + QUrl::toPercentEncoding(QStringLiteral("p a+ss&w")));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("password:item-a:p a+ss&w")));
    r = post(admin, QByteArrayLiteral("op=password&id=item-a&v=a+b"));
    QVERIFY(fake.calls.contains(QStringLiteral("password:item-a:a b")));

    r = post(admin, QByteArrayLiteral("op=priority&id=item-a&v=7"));
    QCOMPARE(r.statusCode, 400);

    r = post(admin, QByteArrayLiteral("op=catpause&v=1"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("cat:1:0")));
    QCOMPARE(post(admin, QByteArrayLiteral("op=catcancel&v=9")).statusCode, 400);

    // Clear Completed needs no selection.
    r = post(admin, QByteArrayLiteral("op=clearcompleted"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("done")).toInt(), 1);
    QVERIFY(fake.calls.contains(QStringLiteral("clearcompleted")));

    // Guests look; they do not touch.
    const qsizetype before = fake.calls.size();
    QCOMPARE(post(guest, QByteArrayLiteral("op=pause&id=item-a")).statusCode, 403);
    QCOMPARE(post(guest, QByteArrayLiteral("op=clearcompleted")).statusCode, 403);
    QCOMPARE(post(QString(), QByteArrayLiteral("op=pause&id=item-a")).statusCode, 401);
    QCOMPARE(fake.calls.size(), before);

    // ...but a guest may still ask what an archive holds, for Preview.
    r = sendRaw(port, QByteArrayLiteral("GET"),
                QStringLiteral("/usenet/entries?ses=%1&id=item-a&file=0").arg(guest));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("entries:item-a:0")));

    server->stop();
}

void tst_WebServer::usenetAddFromThePageCarriesBytesAndOptions()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));
    QVERIFY(!admin.isEmpty());

    fake.nextAdd.itemId = QStringLiteral("new-1");
    fake.nextAdd.outcome = UsenetWebAddOutcome::Added;

    const QString path = QStringLiteral("/usenet/add?ses=%1&name=R.nzb&category=2&priority=1&paused=1");
    const QList<std::pair<QByteArray, QByteArray>> pw{
        {QByteArrayLiteral("X-Nzb-Password"), QUrl::toPercentEncoding(QStringLiteral("pw é"))}};

    Response r = sendRaw(port, QByteArrayLiteral("POST"), path.arg(admin), QByteArrayLiteral("<nzb/>"),
                         QByteArrayLiteral("application/x-nzb"), pw);
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toString(), QStringLiteral("new-1"));
    QCOMPARE(fake.lastData, QByteArrayLiteral("<nzb/>"));
    QCOMPARE(fake.lastName, QStringLiteral("R.nzb"));
    QCOMPARE(fake.lastOptions.category, 2);
    QCOMPARE(fake.lastOptions.priority, 1);
    QVERIFY(fake.lastOptions.paused);
    QCOMPARE(fake.lastOptions.password, QStringLiteral("pw é"));

    // "Already downloaded" is a question the page asks, so it must be told apart.
    fake.nextAdd = {};
    fake.nextAdd.outcome = UsenetWebAddOutcome::AlreadyDownloaded;
    fake.nextAdd.error = QStringLiteral("You already downloaded this.");
    r = sendRaw(port, QByteArrayLiteral("POST"), path.arg(admin), QByteArrayLiteral("<nzb/>"),
                QByteArrayLiteral("application/x-nzb"));
    QCOMPARE(r.statusCode, 409);
    QCOMPARE(r.json.object().value(QStringLiteral("outcome")).toInt(), 4);

    // A link arrives as a form body, and the reply waits for the fetch.
    r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/usenet/add?ses=%1").arg(admin),
                QByteArrayLiteral("url=") + QUrl::toPercentEncoding(QStringLiteral("https://x.test/a.nzb?apikey=k"))
                    + QByteArrayLiteral("&force=1&password=s3cret"),
                QByteArrayLiteral("application/x-www-form-urlencoded"));
    QCOMPARE(r.statusCode, 409);
    QCOMPARE(fake.lastUrl, QStringLiteral("https://x.test/a.nzb?apikey=k"));
    QVERIFY(fake.lastOptions.force);
    QCOMPARE(fake.lastOptions.password, QStringLiteral("s3cret"));

    // "New category..." with an existing name reuses it
    const QList<DownloadCategory> savedCats = m_preferences->categories();
    const auto restore = qScopeGuard([&] { m_preferences->setCategories(savedCats); });
    DownloadCategory tv;
    tv.title = QStringLiteral("TV & more");
    m_preferences->setCategories({DownloadCategory{}, tv});
    sendRaw(port, QByteArrayLiteral("POST"),
            QStringLiteral("/usenet/add?ses=%1&name=R.nzb&category=-1&newcat=tv%20%26%20more").arg(admin),
            QByteArrayLiteral("<nzb/>"), QByteArrayLiteral("application/x-nzb"));
    QCOMPARE(fake.lastOptions.category, 1);

    const qsizetype before = fake.calls.size();
    QCOMPARE(sendRaw(port, QByteArrayLiteral("POST"),
                     QStringLiteral("/usenet/add?ses=%1&category=7").arg(admin),
                     QByteArrayLiteral("<nzb/>"), QByteArrayLiteral("application/x-nzb")).statusCode, 400);
    QCOMPARE(sendRaw(port, QByteArrayLiteral("POST"), path.arg(guest), QByteArrayLiteral("<nzb/>"),
                     QByteArrayLiteral("application/x-nzb")).statusCode, 403);
    QCOMPARE(fake.calls.size(), before);

    server->stop();
}

void tst_WebServer::usenetPageWithoutBackendSaysUnavailable()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(ses))
                .contains(QStringLiteral("Usenet engine unavailable")));
    // The fragment keeps its marker, or the page would reload itself in a loop.
    const QString list = rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet&part=list").arg(ses));
    QVERIFY(list.contains(QStringLiteral("<!--usenet-list-->")));
    QCOMPARE(sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/usenet/action?ses=%1").arg(ses),
                     QByteArrayLiteral("op=pause&id=x"),
                     QByteArrayLiteral("application/x-www-form-urlencoded")).statusCode, 503);

    server->stop();
}

// The session id used to ride in every URL: history, proxy logs, bookmarks, Referer.
void tst_WebServer::webSession_isACookieNotAUrlParameter()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");

    const Response login = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/"),
                                   QByteArrayLiteral("p=admin-pw"), form);
    QCOMPARE(login.statusCode, 303);
    QCOMPARE(login.headers.value(QStringLiteral("location")), QStringLiteral("?w=transfer"));
    const QString cookie = login.headers.value(QStringLiteral("set-cookie"));
    QVERIFY(cookie.contains(QStringLiteral("HttpOnly")));
    QVERIFY(cookie.contains(QStringLiteral("SameSite=Strict")));
    QVERIFY(cookie.startsWith(QStringLiteral("emuleqt_ses_%1=").arg(port)));

    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    // With the cookie: the page, and the id is nowhere in it.
    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses));
    QVERIFY(page.contains(QStringLiteral("nav-tab")));
    QVERIFY(!page.contains(ses));
    // Preview in the download menu: a page stream token, never the session id
    QVERIFY(page.contains(QRegularExpression(QStringLiteral("STREAM_TOKEN='[0-9a-f]{16,}'"))));
    QVERIFY(!page.contains(QStringLiteral("ses=")));

    // The id in the URL (written so the test helper leaves it there) is no session.
    const QString viaUrl = rawGetBody(port, QStringLiteral("/?w=transfer&%73es=%1").arg(ses));
    QVERIFY(viaUrl.contains(QStringLiteral("name=\"login\"")));
    QVERIFY(rawGetBody(port, QStringLiteral("/?w=transfer")).contains(QStringLiteral("name=\"login\"")));

    // Logging out is a POST, expires the cookie and kills the session.
    const Response out = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(ses),
                                 QByteArrayLiteral("w=logout"), form);
    QVERIFY(out.headers.value(QStringLiteral("set-cookie")).contains(QStringLiteral("Max-Age=0")));
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses))
                .contains(QStringLiteral("name=\"login\"")));

    server->stop();
}

// Every page render hands out a token of its own, scoped to the session.
void tst_WebServer::streamToken_differsPerPageRender()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    const QString first = pageStreamToken(rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(ses)));
    const QString second = pageStreamToken(rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(ses)));
    QCOMPARE(first.size(), 32);
    QCOMPARE(second.size(), 32);
    QVERIFY(first != second);
    QVERIFY(first != server->streamToken());

    // Both open the Incoming folder
    for (const QString& token : {first, second}) {
        QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/incoming?token=") + token).statusCode, 200);
    }
    server->stop();
}

// Guests preview and browse Incoming too.
void tst_WebServer::streamToken_guestSessionCanPreview()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));
    QVERIFY(!guest.isEmpty());

    const QString token = pageStreamToken(rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(guest)));
    QVERIFY(!token.isEmpty());
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/incoming?token=") + token).statusCode, 200);
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/incoming/stream?file=notes.txt&token=") + token)
                 .statusCode, 200);

    // Past the token gate: the stand-in resolver is asked
    bool asked = false;
    server->setUsenetStreamResolver([&asked](const UsenetStreamRequest&) {
        asked = true;
        return UsenetStreamSource{};
    });
    const int code = sendRaw(port, "GET", QStringLiteral("/api/v1/usenet/item-a/0/preview?token=") + token)
                         .statusCode;
    QVERIFY(code != 401 && code != 429);
    QVERIFY(asked);
    server->stop();
}

void tst_WebServer::streamToken_revokedOnLogout()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    const QString token = pageStreamToken(rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(ses)));
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/incoming?token=") + token).statusCode, 200);

    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), QByteArrayLiteral("w=logout"),
            QByteArrayLiteral("application/x-www-form-urlencoded"));
    QCOMPARE(server->streamTokens().count(QStringLiteral("web:") + ses), 0);
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/incoming?token=") + token).statusCode, 401);
    // The GUI's is untouched
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/incoming?token=") + server->streamToken())
                 .statusCode, 200);
    server->stop();
}

void tst_WebServer::streamToken_idleExpiry()
{
    using namespace std::chrono_literals;
    qint64 now = 1'000'000;
    StreamTokenStore store([&now] { return now; });

    const QString page = store.mint(QStringLiteral("web:a"), 30min);
    const QString gui = store.mint(QStringLiteral("gui"), 0ms);
    QCOMPARE(store.check(page).value_or(QString()), QStringLiteral("web:a"));
    QCOMPARE(store.check(gui).value_or(QString()), QStringLiteral("gui"));

    // Use keeps it alive
    now += 29 * 60 * 1000;
    QVERIFY(store.check(page).has_value());
    now += 29 * 60 * 1000;
    QVERIFY(store.check(page).has_value());

    // Idle past 30 min: gone; the GUI's never idles
    now += 31 * 60 * 1000;
    QVERIFY(!store.check(page).has_value());
    now += 24LL * 3600 * 1000;
    QVERIFY(store.check(gui).has_value());

    // Unknown, empty and near-miss tokens
    QVERIFY(!store.check(QString()).has_value());
    QVERIFY(!store.check(QString(gui).replace(0, 1, gui.at(0) == u'a' ? u'b' : u'a')).has_value());

    // At most kMaxPerScope per scope, oldest dropped
    const QString oldest = store.mint(QStringLiteral("web:b"), 30min);
    for (qsizetype i = 0; i < StreamTokenStore::kMaxPerScope; ++i)
        (void)store.mint(QStringLiteral("web:b"), 30min);
    QCOMPARE(store.count(QStringLiteral("web:b")), StreamTokenStore::kMaxPerScope);
    QVERIFY(!store.check(oldest).has_value());

    // Touch and revoke
    const QString kept = store.mint(QStringLiteral("web:c"), 30min);
    now += 20 * 60 * 1000;
    store.touchScope(QStringLiteral("web:c"));
    now += 20 * 60 * 1000;
    QVERIFY(store.check(kept).has_value());
    store.revokeScope(QStringLiteral("web:c"));
    QVERIFY(!store.check(kept).has_value());
    QVERIFY(store.check(gui).has_value());
}

void tst_WebServer::streamToken_guiTokenRotatesOnRestart()
{
    auto server = startServer(false, false);
    QVERIFY(server->isRunning());
    const QString before = server->streamToken();
    QCOMPARE(before.size(), 32);
    QCOMPARE(sendRaw(server->port(), "GET", QStringLiteral("/api/v1/incoming?token=") + before).statusCode, 200);

    WebServerConfig config = server->config();
    QVERIFY(server->start(config));
    const QString after = server->streamToken();
    QVERIFY(after != before);
    QCOMPARE(sendRaw(server->port(), "GET", QStringLiteral("/api/v1/incoming?token=") + before).statusCode, 401);
    QCOMPARE(sendRaw(server->port(), "GET", QStringLiteral("/api/v1/incoming?token=") + after).statusCode, 200);
    server->stop();
}

// Nobody gets to make the server hold a large body without logging in first.
void tst_WebServer::post_oversizedBodyBeforeLoginIs413()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");
    const QByteArray big = QByteArrayLiteral("p=") + QByteArray(100 * 1024, 'x');

    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/"), big, form).statusCode, 413);
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/usenet/add?name=R.nzb"), QByteArray(100 * 1024, 'x'),
                     QByteArrayLiteral("application/x-nzb")).statusCode, 413);
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/api/v1/usenet"), QByteArray(100 * 1024, 'x'),
                     QByteArrayLiteral("application/x-nzb")).statusCode, 413);
    QVERIFY(fake.calls.isEmpty());

    // A wrong session or key is no session
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/usenet/add?ses=deadbeef&name=R.nzb"),
                     QByteArray(100 * 1024, 'x'), QByteArrayLiteral("application/x-nzb")).statusCode, 413);
    QCOMPARE(sendRaw(port, "POST", QStringLiteral("/"), big, form,
                     {{QByteArrayLiteral("X-Api-Key"), QByteArrayLiteral("wrong")}}).statusCode, 413);

    // Small bodies still log in
    QVERIFY(!webLogin(port, QStringLiteral("admin-pw")).isEmpty());
    server->stop();
}

void tst_WebServer::post_largeNzbWithSessionIsAccepted()
{
    FakeUsenetBackend fake;
    auto server = startUsenetUi(&fake);
    const uint16 port = server->port();
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!admin.isEmpty());

    fake.nextAdd.itemId = QStringLiteral("big-1");
    fake.nextAdd.outcome = UsenetWebAddOutcome::Added;
    const QByteArray nzb = QByteArrayLiteral("<nzb>") + QByteArray(2 * 1024 * 1024, 'x')
                         + QByteArrayLiteral("</nzb>");
    const Response r = sendRaw(port, "POST", QStringLiteral("/usenet/add?ses=%1&name=R.nzb").arg(admin),
                               nzb, QByteArrayLiteral("application/x-nzb"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toString(), QStringLiteral("big-1"));
    QCOMPARE(fake.lastData.size(), nzb.size());
    server->stop();
}

// Wrong API keys back off like passwords do; a right key is not looked at then.
void tst_WebServer::apiKey_backsOffAfterFailures()
{
    auto server = startServer(false, true);
    const uint16 port = server->port();
    const auto get = [&](const QByteArray& key) {
        return sendRaw(port, "GET", QStringLiteral("/api/v1/stats"), {}, {},
                       {{QByteArrayLiteral("X-Api-Key"), key}});
    };

    // A missing key is no guess
    for (int i = 0; i < 5; ++i)
        QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/stats")).statusCode, 401);
    QCOMPARE(get(m_apiKey.toUtf8()).statusCode, 200);

    for (int i = 0; i < WebSessionManager::kFreeLoginTries; ++i)
        QCOMPARE(get(QByteArrayLiteral("wrong")).statusCode, 401);

    const Response wait = get(QByteArrayLiteral("wrong"));
    QCOMPARE(wait.statusCode, 429);
    QVERIFY(wait.headers.value(QStringLiteral("retry-after")).toInt() > 0);
    QCOMPARE(get(m_apiKey.toUtf8()).statusCode, 429);

    // Bearer goes through the same gate
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/stats"), {}, {},
                     {{QByteArrayLiteral("Authorization"), "Bearer " + m_apiKey.toUtf8()}}).statusCode, 429);

    // Web logins count separately
    auto ui = startUsenetUi(nullptr);
    QVERIFY(!webLogin(ui->port(), QStringLiteral("admin-pw")).isEmpty());
    ui->stop();
    server->stop();
}

// A GET shows and never acts: a link, a reload or a browser prefetch must change
// nothing, and neither must a form on somebody else's page.
void tst_WebServer::webActions_needAPostFromOurOwnPages()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QStringList savedTemp = thePrefs.tempDirs();
    const auto restore = qScopeGuard([&] {
        m_downloadQueue->deleteAll();
        thePrefs.setTempDirs(savedTemp);
    });
    thePrefs.setTempDirs({temp.path()});
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));
    QVERIFY(!admin.isEmpty() && !guest.isEmpty());

    const uint8 md4[16] = {0x58, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const QByteArray link = QUrl::toPercentEncoding(
        QStringLiteral("ed2k://|file|plain.bin|1000|%1|/").arg(md4str(md4)));

    // As a GET, session and all: nothing.
    rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&ed2k=%2").arg(admin, QString::fromLatin1(link)));
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    // Posted from another site's page: refused.
    Response r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(admin),
                         QByteArrayLiteral("w=transfer&ed2k=") + link, form,
                         {{QByteArrayLiteral("Origin"), QByteArrayLiteral("http://evil.example")}});
    QCOMPARE(r.statusCode, 403);
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    // A guest may look, not act.
    r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(guest),
                QByteArrayLiteral("w=transfer&ed2k=") + link, form);
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    // Our own page (the browser names us as the origin): done, then a redirect so
    // a reload repeats nothing.
    r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(admin),
                QByteArrayLiteral("w=transfer&ed2k=") + link, form,
                {{QByteArrayLiteral("Origin"), QByteArrayLiteral("http://127.0.0.1:") + QByteArray::number(port)}});
    QCOMPARE(r.statusCode, 303);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=transfer"));
    QCOMPARE(m_downloadQueue->fileCount(), 1);

    // Cancel takes the download out of the queue, not just its files off the disk —
    // a listed entry would write its .part.met again on the next save.
    BackgroundFileWriter::instance().flush();   // mets are saved on the writer thread
    QVERIFY(!QDir(temp.path()).entryList({QStringLiteral("*.part.met")}).isEmpty());
    r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(admin),
                QByteArrayLiteral("w=transfer&op=cancel&file=") + md4str(md4).toLatin1(), form);
    QCOMPARE(r.statusCode, 303);
    QCOMPARE(m_downloadQueue->fileCount(), 0);
    QVERIFY(QDir(temp.path()).entryList({QStringLiteral("*.part*")}).isEmpty());

    server->stop();
}

void tst_WebServer::webLogin_backsOffAfterRepeatedFailures()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");
    const auto tryPassword = [&](const QByteArray& pw) {
        return sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/"), QByteArrayLiteral("p=") + pw, form);
    };

    for (int i = 0; i < 3; ++i) {
        const Response r = tryPassword("wrong");
        QVERIFY(r.headers.value(QStringLiteral("set-cookie")).isEmpty());
        QVERIFY(!r.headers.contains(QStringLiteral("retry-after")));
    }
    // From the fourth on the guess is not looked at — not even a right one.
    Response r = tryPassword("wrong");
    QVERIFY(r.headers.contains(QStringLiteral("retry-after")));
    r = tryPassword("admin-pw");
    QVERIFY(r.headers.contains(QStringLiteral("retry-after")));
    QVERIFY(r.headers.value(QStringLiteral("set-cookie")).isEmpty());

    server->stop();
}

void tst_WebServer::loginBackoff_timeline()
{
    WebSessionManager sessions;
    const QString client = QStringLiteral("192.0.2.7");
    qint64 now = 1'000'000;

    for (int i = 0; i < 3; ++i) {
        QCOMPARE(sessions.loginWaitSeconds(client, now), 0);
        sessions.noteLoginFailure(client, now);
        now += 100;
    }
    QCOMPARE(sessions.loginWaitSeconds(client, now), 5);          // 3 failures: 5 s
    QCOMPARE(sessions.loginWaitSeconds(QStringLiteral("192.0.2.8"), now), 0);   // per client

    now += 5000;
    QCOMPARE(sessions.loginWaitSeconds(client, now), 0);
    sessions.noteLoginFailure(client, now);
    QCOMPARE(sessions.loginWaitSeconds(client, now), 10);         // doubles
    for (int i = 0; i < 20; ++i)
        sessions.noteLoginFailure(client, now);
    QCOMPARE(sessions.loginWaitSeconds(client, now), 15 * 60);    // capped

    sessions.noteLoginSuccess(client);
    QCOMPARE(sessions.loginWaitSeconds(client, now), 0);

    // An hour of quiet forgets the earlier failures.
    sessions.noteLoginFailure(client, now);
    sessions.noteLoginFailure(client, now);
    sessions.noteLoginFailure(client, now + 61 * 60 * 1000);
    QCOMPARE(sessions.loginWaitSeconds(client, now + 61 * 60 * 1000), 0);
}

// The options form used to submit "saveprefs" to a server that never read it.
void tst_WebServer::webOptionsForm_savesOrChangesNothing()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));

    const QString nickBefore = m_preferences->nick();
    const uint32 upBefore = m_preferences->maxUpload();
    const uint16 tcpBefore = m_preferences->port();
    const auto restore = qScopeGuard([&] {
        m_preferences->setNick(nickBefore);
        m_preferences->setMaxUpload(upBefore);
        m_preferences->setPort(tcpBefore);
    });
    const auto submit = [&](const QString& ses, const QByteArray& fields) {
        return sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(ses),
                       QByteArrayLiteral("w=options&saveprefs=true&") + fields, form);
    };

    // The page offers the form with the current values.
    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=options").arg(admin));
    QVERIFY(page.contains(QStringLiteral("name=\"saveprefs\"")));
    QVERIFY(!page.contains(QStringLiteral("[FormOff]")));
    QVERIFY(!page.contains(QStringLiteral("[Session]")));

    // A guest cannot save.
    submit(guest, "nick=Guest+Was+Here&maxdown=1&maxup=1&port=4000&udpport=4001");
    QCOMPARE(m_preferences->nick(), nickBefore);
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=options").arg(guest))
                .contains(QStringLiteral("disabled")));

    // One bad field: nothing changes, and the page says so once.
    Response r = submit(admin, "nick=Web+Nick&maxdown=500&maxup=-5&port=4000&udpport=4001");
    QCOMPARE(r.statusCode, 303);
    QCOMPARE(m_preferences->nick(), nickBefore);
    QCOMPARE(m_preferences->port(), tcpBefore);
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=options").arg(admin));
    QVERIFY(page.contains(QStringLiteral("class=\"failed\"")));
    QVERIFY(!rawGetBody(port, QStringLiteral("/?ses=%1&w=options").arg(admin))
                 .contains(QStringLiteral("class=\"failed\"")));
    submit(admin, "nick=Web+Nick&maxdown=500&maxup=50&port=70000&udpport=4001");
    QCOMPARE(m_preferences->nick(), nickBefore);

    // All good: applied.
    r = submit(admin, "nick=Web+Nick&maxdown=500&maxup=50&port=4000&udpport=4001");
    QCOMPARE(r.statusCode, 303);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=options"));
    QCOMPARE(m_preferences->nick(), QStringLiteral("Web Nick"));
    QCOMPARE(m_preferences->maxDownload(), uint32{500});
    QCOMPARE(m_preferences->maxUpload(), uint32{50});
    QCOMPARE(m_preferences->port(), uint16{4000});
    QCOMPARE(m_preferences->udpPort(), uint16{4001});
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=options").arg(admin));
    QVERIFY(page.contains(QStringLiteral("value=\"Web Nick\"")));

    // With a daemon behind it: its apply path, and the page says where it listens
    const auto restoreUdp = qScopeGuard([&, udp = m_preferences->udpPort()] {
        m_preferences->setUdpPort(udp);
        m_apiBackend.nextPrefReport = {};
        server->setApiBackend(nullptr);
    });
    server->setApiBackend(&m_apiBackend);
    m_apiBackend.calls.clear();
    m_apiBackend.nextPrefReport.ports = PortApplyResult::Applied;
    m_apiBackend.nextPrefReport.tcpPort = 4002;
    m_apiBackend.nextPrefReport.udpPort = 4003;
    submit(admin, "nick=Web+Nick&maxdown=500&maxup=50&port=4002&udpport=4003");
    QVERIFY(m_apiBackend.calls.contains(QStringLiteral("pref:port")));
    QCOMPARE(m_preferences->port(), uint16{4002});
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=options").arg(admin));
    QVERIFY2(page.contains(QStringLiteral("TCP 4002, UDP 4003")), qPrintable(page.left(4000)));

    server->stop();
}

void tst_WebServer::webSearchForm_offlineSaysItWaits()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));

    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=search").arg(admin));
    QVERIFY(page.contains(QStringLiteral("name=\"tosearch\"")));
    QVERIFY(!page.contains(QStringLiteral("[Search")));     // every key filled
    QVERIFY(!page.contains(QStringLiteral("[FormOff]")));

    const Response r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(admin),
                               QByteArrayLiteral("w=search&tosearch=holiday&type=Video&method=server"),
                               QByteArrayLiteral("application/x-www-form-urlencoded"));
    QCOMPARE(r.statusCode, 303);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=search"));

    // Nothing is connected in this fixture: the search is kept and the page says
    // what it waits for — as a notice, not as a failure.
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=search").arg(admin));
    QVERIFY(page.contains(QStringLiteral("waiting-for-server-connection")));
    QVERIFY(!page.contains(QStringLiteral("class=\"failed\"")));

    server->stop();
}

void tst_WebServer::webSearchForm_keepsTheNetworkBoxes()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));

    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=search").arg(admin));
    QVERIFY(page.contains(QStringLiteral("name=\"torrent\">")));
    QVERIFY(!page.contains(QStringLiteral("[Blend")));

    sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(admin),
            QByteArrayLiteral("w=search&tosearch=holiday&method=server&torrent=1&web=1"),
            QByteArrayLiteral("application/x-www-form-urlencoded"));
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=search").arg(admin));
    QVERIFY(page.contains(QStringLiteral("name=\"usenet\">")));
    QVERIFY(page.contains(QStringLiteral("name=\"torrent\" checked>")));
    QVERIFY(page.contains(QStringLiteral("name=\"web\" checked>")));

    server->stop();
}

void tst_WebServer::webHosterPage_listsAndActs()
{
    FakeHosterBackend fake;
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ true,
                              eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&fake](WebServer& s, WebServerConfig& config) {
        s.setHosterBackend(&fake);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=hoster").arg(ses));
    QVERIFY(page.contains(QStringLiteral("nav-tab active\"><a href=\"?w=hoster\"")));
    QVERIFY(page.contains(QStringLiteral("&lt;i&gt;clip&lt;/i&gt;.mkv")));
    QVERIFY(page.contains(QStringLiteral("width:25.0%")));
    QVERIFY(page.contains(QStringLiteral("https://files.test/x")));   // no name: the link
    QVERIFY(!page.contains(QStringLiteral("[Hoster")));
    QVERIFY(page.contains(QStringLiteral(">Higher</td>")));   // the Priority column

    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");
    // priority: ticked packages and items; out of range is no request
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), QByteArrayLiteral("w=hoster&op=priority&prio=-3&pkgs=5&ids=7&ids=8"), form);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), QByteArrayLiteral("w=hoster&op=priority&prio=4&ids=7"), form);
    QCOMPARE(fake.calls, QStringList{QStringLiteral("priority:5:7,8:-3")});
    fake.calls.clear();
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), QByteArrayLiteral("w=hoster&op=pause&ids=7&ids=8"), form);
    QCOMPARE(fake.calls, (QStringList{QStringLiteral("pause:7"), QStringLiteral("pause:8")}));
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=hoster").arg(ses))
                .contains(QStringLiteral("1 of 2 download(s) did not take it.")));

    fake.calls.clear();
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            QByteArrayLiteral("w=hoster&op=add&package=Pack&links=") + QUrl::toPercentEncoding(
                QStringLiteral("https://files.test/a\r\n\r\n https://files.test/b ")), form);
    QCOMPARE(fake.calls, QStringList{QStringLiteral("add:https://files.test/a\nhttps://files.test/b:Pack")});

    // containers ride a multipart form; an empty file input sends a nameless part
    fake.calls.clear();
    const QByteArray boundary = "----b0und";
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            multipartBody(boundary, {{"w", "hoster"}, {"op", "add"}, {"links", ""}, {"package", ""}},
                          {{"containers", "a.dlc", "good"}, {"containers", "b.rsdf", "bad"}, {"containers", "", ""}}),
            "multipart/form-data; boundary=" + boundary);
    QCOMPARE(fake.calls, (QStringList{QStringLiteral("container:a.dlc:good"), QStringLiteral("container:b.rsdf:bad")}));
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=hoster").arg(ses));
    QVERIFY(page.contains(QStringLiteral("a.dlc: 3 link(s) added")));
    QVERIFY(page.contains(QStringLiteral("b.rsdf: no links added: invalid")));
    QVERIFY(!page.contains(QStringLiteral("Opening")));

    // hoster proxy: marks, details, start and stop, the cache
    QVERIFY(page.contains(QStringLiteral("Not verified")));
    QVERIFY(page.contains(QStringLiteral("data-private=\"1\"")));
    QVERIFY(page.contains(QStringLiteral("&lt;i&gt;cached&lt;/i&gt;")));
    QVERIFY(!page.contains(QStringLiteral("[Cache")) && !page.contains(QStringLiteral("[Proxy")));
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=hoster&id=9").arg(ses));
    QVERIFY(page.contains(QStringLiteral("abcdef01</td>")));
    QVERIFY(page.contains(QStringLiteral("Own account</td>")));
    QVERIFY(page.contains(QStringLiteral("2 piece(s) checked with your own account.")));
    QVERIFY(page.contains(QStringLiteral("&lt;b&gt;")));
    QVERIFY(!page.contains(QStringLiteral("[Proxy")));
    fake.calls.clear();
    const auto post = [&](const QByteArray& body) { sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), body, form); };
    post("w=hoster&op=proxy&ids=7&ids=9&allowprivate=0");   // 9: private, refused
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=hoster").arg(ses))
                .contains(QStringLiteral("1 of 2 download(s) did not take it. The link may carry your login or session.")));
    post("w=hoster&op=proxy&ids=9&allowprivate=1");
    post("w=hoster&op=proxystop&ids=7");
    post("w=hoster&op=cacheremove&ids=" + QByteArray(64, 'c') + "%3A200");
    post("w=hoster&op=cacheunseed&ids=" + QByteArray(64, 'c') + "%3A200");
    QCOMPARE(fake.calls, (QStringList{QStringLiteral("proxy:7:1"), QStringLiteral("proxy:9:1"), QStringLiteral("proxy:7:0"),
                                      QStringLiteral("cache:1:cc:200:"), QStringLiteral("cache:3:cc:200:")}));

    // an unknown op does nothing
    fake.calls.clear();
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), QByteArrayLiteral("w=hoster&op=password&ids=7"), form);
    QVERIFY(fake.calls.isEmpty());
    // the REST route exists and wants the key
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/hoster"), {}, {}).statusCode, 401);

    server->stop();
}

void tst_WebServer::webHosterPage_packagesHoldTheirItems()
{
    FakeHosterBackend fake;
    const auto item = [](int id, int packageId, int state, int done, const QString& host) {
        QCborMap m{{QStringLiteral("id"), id}, {QStringLiteral("name"), QStringLiteral("part%1.rar").arg(id)},
                   {QStringLiteral("host"), host}, {QStringLiteral("size"), 100}, {QStringLiteral("done"), done},
                   {QStringLiteral("state"), state}, {QStringLiteral("packageId"), packageId}};
        if (packageId != 0)
            m.insert(QStringLiteral("package"), QStringLiteral("<b>Pack%1</b>").arg(packageId));
        return m;
    };
    // package 4's items are not next to each other
    fake.packaged = {item(1, 4, 8, 100, QStringLiteral("a.test")), item(2, 0, 3, 0, QStringLiteral("a.test")),
                     item(3, 4, 5, 50, QStringLiteral("b.test")), item(5, 6, 8, 100, QStringLiteral("a.test"))};
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false,
                              eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&fake](WebServer& s, WebServerConfig& config) {
        s.setHosterBackend(&fake);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=hoster").arg(ses));

    // each package once, its items right after it and collapsed, the loose one by itself
    QStringList order;
    static const QRegularExpression rowRe(QStringLiteral("<tr class=\"tree-head\" data-group=\"(\\d+)\"|name=\"ids\" value=\"(\\d+)\""));
    for (auto it = rowRe.globalMatch(page.section(QStringLiteral("data-filter=\"hosterpkg\""), 1).section(QStringLiteral("</table>"), 0, 0)); it.hasNext();) {
        const auto m = it.next();
        order << (m.captured(1).isEmpty() ? m.captured(2) : QLatin1Char('p') + m.captured(1));
    }
    QCOMPARE(order, (QStringList{QStringLiteral("p4"), QStringLiteral("1"), QStringLiteral("3"), QStringLiteral("2"),
                                 QStringLiteral("p6"), QStringLiteral("5")}));
    QCOMPARE(page.count(QStringLiteral("<tr class=\"tree-child\" data-in=\"4\"")), 2);
    QCOMPARE(page.count(QStringLiteral("data-private=\"0\" hidden>")), 3);
    const QString head = page.section(QStringLiteral("data-group=\"4\""), 1).section(QStringLiteral("</tr>"), 0, 0);
    QVERIFY(head.contains(QStringLiteral("&lt;b&gt;Pack4&lt;/b&gt;</td>")));
    QVERIFY(head.contains(QStringLiteral("a.test, b.test</td>")));
    QVERIFY(head.contains(QStringLiteral("width:75.0%")));
    QVERIFY(head.contains(QStringLiteral("Downloading, 1 of 2 complete")));
    QVERIFY(!page.contains(QStringLiteral("[Hoster")));

    server->stop();
}

#ifdef EMULE_HAVE_BITTORRENT
void tst_WebServer::webTorrentsPage_listsAndActs()
{
    FakeTorrentBackend fake;
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false,
                              eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&fake](WebServer& s, WebServerConfig& config) {
        s.setTorrentBackend(&fake);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents").arg(ses));
    QVERIFY(page.contains(QStringLiteral("nav-tab active\"><a href=\"?w=torrents\"")));
    QVERIFY(page.contains(QStringLiteral("Alpha")));
    QVERIFY(page.contains(QStringLiteral("Seeding")));
    QVERIFY(page.contains(QStringLiteral("width:40.0%")));
    QVERIFY(!page.contains(QStringLiteral("[Torrent")));
    QVERIFY(!page.contains(QStringLiteral("Availability")));   // no file table until one is picked

    // file rows only under an expanded torrent of several files; nothing is asked for before
    QVERIFY(!page.contains(QStringLiteral("data-in=")));
    QVERIFY(!fake.calls.contains(QStringLiteral("details:") + FakeTorrentBackend::idA()));
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents&open=%2&open=%3&open=nope")
                                .arg(ses, FakeTorrentBackend::idA(), FakeTorrentBackend::idB()));
    QCOMPARE(page.count(QStringLiteral("data-in=\"%1\"").arg(FakeTorrentBackend::idA())), 3);
    QVERIFY(!page.contains(QStringLiteral("data-in=\"%1\"").arg(FakeTorrentBackend::idB())));
    QVERIFY(page.indexOf(QStringLiteral("data-in=")) < page.indexOf(QStringLiteral("Beta")));
    QVERIFY(!page.contains(QStringLiteral("[Torrent")));

    // folders as rows of their own, before what is in them (report 101)
    fake.paths = {QStringLiteral("Alpha/x/deep/a.mkv"), QStringLiteral("Alpha/b.txt"), QStringLiteral("Alpha/x/c.mkv")};
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents&open=%2").arg(ses, FakeTorrentBackend::idA()));
    QCOMPARE(page.count(QStringLiteral("data-in=\"%1\"").arg(FakeTorrentBackend::idA())), 5);
    const qsizetype folderX = page.indexOf(QStringLiteral("data-under=\"\" data-dir=\"x\""));
    const qsizetype folderDeep = page.indexOf(QStringLiteral("data-under=\"x\" data-dir=\"x/deep\""));
    const qsizetype fileA = page.indexOf(QStringLiteral("data-under=\"x/deep\""));
    QVERIFY(folderX > 0 && folderX < folderDeep && folderDeep < fileA);
    QVERIFY(fileA < page.indexOf(QStringLiteral("title=\"Alpha/b.txt\"")));
    QVERIFY(!page.contains(QStringLiteral("[Torrent")));
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents&id=%2").arg(ses, FakeTorrentBackend::idA()));
    QVERIFY(page.contains(QStringLiteral("style=\"width:32px\"")));   // a.mkv, two folders down
    QVERIFY(!page.contains(QStringLiteral("[Torrent")));
    fake.paths.clear();

    // the name links to its file table, with qBittorrent's availability column
    const QString idUrl = QString::fromLatin1(QUrl::toPercentEncoding(FakeTorrentBackend::idA()));
    QVERIFY(page.contains(QStringLiteral("?w=torrents&amp;id=") + idUrl));
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents&id=%2").arg(ses, idUrl));
    QVERIFY(page.contains(QStringLiteral("Availability")));
    QVERIFY(page.contains(QStringLiteral(">25.0%<")));
    QVERIFY(page.contains(QStringLiteral(">N/A<")));
    QVERIFY(!page.contains(QStringLiteral("[TorrentFile")));
    // each file row links its preview stream with a working page token
    const QRegularExpression previewHref(QStringLiteral("href=\"(api/v1/torrents/[^\"]+/1/preview\\?token=[0-9a-f]+)\""));
    const QRegularExpressionMatch previewMatch = previewHref.match(page);
    QVERIFY2(previewMatch.hasMatch(), qPrintable(page));
    QVERIFY(previewMatch.captured(1).startsWith(QStringLiteral("api/v1/torrents/")
                                                + QString::fromLatin1(QUrl::toPercentEncoding(FakeTorrentBackend::idA(), ":"))
                                                + QLatin1Char('/')));
    fake.calls.clear();

    const QByteArray form = QByteArrayLiteral("application/x-www-form-urlencoded");
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            QByteArrayLiteral("w=torrents&op=delete&ids=") + QUrl::toPercentEncoding(FakeTorrentBackend::idA()), form);
    QCOMPARE(fake.calls, QStringList{QStringLiteral("remove:%1:true").arg(FakeTorrentBackend::idA())});

    fake.nextAdd.outcome = TorrentWebAddOutcome::Added;
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            QByteArrayLiteral("w=torrents&op=add&paused=1&links=") + QUrl::toPercentEncoding(
                QStringLiteral("magnet:?xt=urn:btih:") + QString(40, QLatin1Char('c'))), form);
    QCOMPARE(fake.lastMagnet, QStringLiteral("magnet:?xt=urn:btih:") + QString(40, QLatin1Char('c')));
    QVERIFY(fake.lastPaused);
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents").arg(ses));
    QVERIFY(page.contains(QStringLiteral("1 torrent(s) added")));

    // a .torrent upload: binary, CR LF inside, kept byte for byte
    const QByteArray torrent = QByteArrayLiteral("d8:announce\r\n--x\0\xff\r\ne");
    const QByteArray boundary = "----b0und";
    fake.lastPaused = true;
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            multipartBody(boundary, {{"w", "torrents"}, {"op", "add"}, {"links", ""}},
                          {{"torrents", "x.torrent", torrent}}),
            "multipart/form-data; boundary=" + boundary);
    QCOMPARE(fake.lastFile, torrent);
    QVERIFY(!fake.lastPaused);
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents").arg(ses)).contains(QStringLiteral("1 torrent(s) added")));

    fake.isRunning = false;
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=torrents").arg(ses)).contains(QStringLiteral("BitTorrent is off.")));

    server->stop();
}
#endif

void tst_WebServer::webEd2kActionRefusesAMetaHash()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QStringList savedTemp = thePrefs.tempDirs();
    const auto restore = qScopeGuard([&] {
        m_downloadQueue->deleteAll();
        thePrefs.setTempDirs(savedTemp);
    });
    thePrefs.setTempDirs({temp.path()});
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());
    const auto addLink = [&](const uint8* hash, const QString& name) {
        const QString link = QStringLiteral("ed2k://|file|%1|1000|%2|/").arg(name, md4str(hash));
        sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/?ses=%1").arg(ses),
                QByteArrayLiteral("w=transfer&ed2k=") + QUrl::toPercentEncoding(link),
                QByteArrayLiteral("application/x-www-form-urlencoded"));
    };

    // an eNode torrent row's meta hash is no eD2K file
    const auto meta = enodemeta::build(enodemeta::Kind::BtV1, 0, 0, QByteArray(20, '\x33'));
    QVERIFY(meta);
    addLink(meta->data(), QStringLiteral("torrent.mkv"));
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    // control: a real link is queued, into the configured temp dir
    const uint8 md4[16] = {0x57, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    addLink(md4, QStringLiteral("plain.bin"));
    QCOMPARE(m_downloadQueue->fileCount(), 1);
    BackgroundFileWriter::instance().flush();
    QCOMPARE(QDir(temp.path()).entryList({QStringLiteral("*.part.met")}, QDir::Files).size(), 1);

    server->stop();
}

// ---------------------------------------------------------------------------
// Web UI: live updates, filters, bulk actions, add anywhere, new pages
// ---------------------------------------------------------------------------

namespace {

const QByteArray kForm = QByteArrayLiteral("application/x-www-form-urlencoded");

} // namespace

void tst_WebServer::webUi_pagesMarkTheirLivePartsAndFilters()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses));
    QVERIFY(page.contains(QStringLiteral("data-live=\"downloads\"")));
    QVERIFY(page.contains(QStringLiteral("data-live=\"uploads\"")));
    QVERIFY(page.contains(QStringLiteral("data-filter=\"downloads\"")));
    QVERIFY(page.contains(QStringLiteral("class=\"checkall\"")));
    // header: theme, speed menu with the limits, manifest, viewport for phones
    QVERIFY(page.contains(QStringLiteral("id=\"theme-select\"")));
    QVERIFY(page.contains(QStringLiteral("id=\"speedmenu\"")));
    QVERIFY(page.contains(QStringLiteral("rel=\"manifest\"")));
    QVERIFY(page.contains(QStringLiteral("name=\"viewport\"")));
    QVERIFY(page.contains(QStringLiteral("@media (max-width: 760px)")));
    QVERIFY(page.contains(QStringLiteral("html[data-theme=\"dark\"]")));
    QVERIFY(page.contains(QStringLiteral("?w=messages")));
    QVERIFY(page.contains(QStringLiteral("?w=scheduler")));
    // no ed3k backend: no ed3k tab
    QVERIFY(page.contains(QStringLiteral("nav-tab \" hidden><a href=\"?w=ed3k\"")));
    // every template variable was filled
    static const QRegularExpression leftover(QStringLiteral("\\[(Limit|Cap|AltSpeed|UiNotice|ChatIn|Ed3kTabHidden|AdminHidden|TransferCategoryOptions|DownloadStatus\\w*)\\]"));
    QVERIFY2(!leftover.match(page).hasMatch(), qPrintable(leftover.match(page).captured(0)));

    for (const char* w : {"shared", "server", "stats", "graphs", "log"})
        QVERIFY2(rawGetBody(port, QStringLiteral("/?ses=%1&w=%2").arg(ses, QLatin1String(w))).contains(QStringLiteral("data-live=")), w);
    server->stop();
}

void tst_WebServer::webUi_livePollKeepsItsStreamToken()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    static const QRegularExpression tokenRx(QStringLiteral("STREAM_TOKEN='([0-9a-f]+)'"));
    const QString first = tokenRx.match(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses))).captured(1);
    QVERIFY(!first.isEmpty());
    // the poll hands it back and gets it again, so a playing preview keeps working
    QCOMPARE(tokenRx.match(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&st=%2").arg(ses, first))).captured(1), first);
    // an unknown one is not taken over
    const QString other = tokenRx.match(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&st=%2").arg(ses, QString(32, u'0')))).captured(1);
    QVERIFY(!other.isEmpty());
    QVERIFY(other != QString(32, u'0'));
    // nor one of another session
    const QString ses2 = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(tokenRx.match(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&st=%2").arg(ses2, first))).captured(1) != first);
    server->stop();
}

void tst_WebServer::webUi_statusNeedsASessionAndListsFinishedDownloads()
{
    FakeHosterBackend hoster;
    auto server = startServer(true, false, eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&hoster](WebServer& s, WebServerConfig& config) {
        s.setHosterBackend(&hoster);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/ui/status")).statusCode, 401);

    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const Response r = sendRaw(port, "GET", QStringLiteral("/ui/status?ses=%1").arg(ses));
    QCOMPARE(r.statusCode, 200);
    const QJsonObject o = QJsonDocument::fromJson(r.rawBody).object();
    QVERIFY(o.contains(QStringLiteral("down")));
    QVERIFY(o.contains(QStringLiteral("limitDown")));
    QCOMPARE(o.value(QStringLiteral("chatIn")).toInt(), 0);
    // the hoster's failed item 8, named by its URL
    const QJsonArray failed = o.value(QStringLiteral("failed")).toArray();
    QCOMPARE(failed.size(), 1);
    QCOMPARE(failed.at(0).toArray().at(0).toString(), QStringLiteral("h:8"));
    QCOMPARE(failed.at(0).toArray().at(1).toString(), QStringLiteral("https://files.test/x"));
    QVERIFY(o.value(QStringLiteral("done")).toArray().isEmpty());
    server->stop();
}

void tst_WebServer::webUi_manifestOpensMagnetLinksOnAddLink()
{
    auto server = startUsenetUi(nullptr);
    // no session: browsers fetch it without credentials
    const Response r = sendRaw(server->port(), "GET", QStringLiteral("/manifest.webmanifest"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.headers.value(QStringLiteral("content-type")).startsWith(QStringLiteral("application/manifest+json")));
    const QJsonObject m = QJsonDocument::fromJson(r.rawBody).object();
    QCOMPARE(m.value(QStringLiteral("display")).toString(), QStringLiteral("standalone"));
    const QJsonObject handler = m.value(QStringLiteral("protocol_handlers")).toArray().at(0).toObject();
    QCOMPARE(handler.value(QStringLiteral("protocol")).toString(), QStringLiteral("magnet"));
    QCOMPARE(handler.value(QStringLiteral("url")).toString(), QStringLiteral("/?w=addlink&link=%s"));
    // its icons ship with the bundle
    for (const QJsonValue& icon : m.value(QStringLiteral("icons")).toArray())
        QVERIFY(QFile::exists(eMule::testing::projectDataDir() + QStringLiteral("/config/webserver/")
                              + icon.toObject().value(QStringLiteral("src")).toString()));
    server->stop();
}

void tst_WebServer::webUi_addLinkSurvivesTheLogin()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString magnet = QStringLiteral("magnet:?xt=urn:btih:") + QString(40, u'c') + QStringLiteral("&dn=a<b>");
    const QString encoded = QString::fromLatin1(QUrl::toPercentEncoding(magnet));

    // no session: the login form carries the link on
    const QString login = rawGetBody(port, QStringLiteral("/?w=addlink&link=") + encoded);
    QVERIFY(login.contains(QStringLiteral("name=\"login\"")));
    const QString next = QStringLiteral("addlink&link=") + encoded;
    QVERIFY2(login.contains(QStringLiteral("name=\"next\" value=\"addlink&amp;link=") + encoded + u'"'), qPrintable(login));

    Response r = sendRaw(port, "POST", QStringLiteral("/"),
                         "p=admin-pw&next=" + QUrl::toPercentEncoding(next), kForm);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=") + next);
    // anything else goes to Transfer as before
    r = sendRaw(port, "POST", QStringLiteral("/"), "p=admin-pw&next=" + QUrl::toPercentEncoding(QStringLiteral("//evil.test")), kForm);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=transfer"));
    r = sendRaw(port, "POST", QStringLiteral("/"), "p=admin-pw&next=" + QUrl::toPercentEncoding(QStringLiteral("addlink&link=a\r\nX: y")), kForm);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=transfer"));

    // logged in: the page shows the link, escaped, and adds nothing by itself
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=addlink&link=%2").arg(ses, encoded));
    QVERIFY(page.contains(QStringLiteral("dn=a&lt;b&gt;</textarea>")));
    server->stop();
}

// qDonkey's Web UI button (GetWebAccess)
void tst_WebServer::webUi_ticketSignsInOnce()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const auto [id, secret] = server->issueLoginTicket();
    QVERIFY(!id.isEmpty() && !secret.isEmpty());
    const auto get = [&](const QByteArray& path) { return sendRaw(port, "GET", QString::fromLatin1(path)); };

    // the proof, which does not use it up
    QCOMPARE(rawGetBody(port, QStringLiteral("/ui/hello?n=abc&id=") + QString::fromLatin1(id)).toLatin1(),
             QMessageAuthenticationCode::hash("emuleqt-webabc", secret, QCryptographicHash::Sha256).toHex());
    QCOMPARE(rawGetStatus(port, QStringLiteral("/ui/hello?n=abc&id=ff"), false), 404);

    const Response in = get("/?ticket=" + id + '.' + secret);
    const QString cookie = in.headers.value(QStringLiteral("set-cookie"));
    QVERIFY2(cookie.contains(QStringLiteral("HttpOnly")), qPrintable(cookie));
    const Response page = sendRaw(port, "GET", QStringLiteral("/?w=transfer"), {}, {},
                                  {{"Cookie", cookie.section(u';', 0, 0).toLatin1()}});
    QVERIFY(!page.rawBody.contains("name=\"login\""));
    // once only
    QVERIFY(!get("/?ticket=" + id + '.' + secret).headers.contains(QStringLiteral("set-cookie")));
    // a wrong secret ends it
    const auto [id2, secret2] = server->issueLoginTicket();
    QVERIFY(!get("/?ticket=" + id2 + ".00").headers.contains(QStringLiteral("set-cookie")));
    QVERIFY(!get("/?ticket=" + id2 + '.' + secret2).headers.contains(QStringLiteral("set-cookie")));
    server->stop();

    WebSessionManager m;
    const auto t = m.issueTicket(1000);
    QVERIFY(m.loginByTicket(t.id, t.secret, 1000 + WebSessionManager::kTicketLifeMs).isEmpty());

    auto off = startServer(/*webUiEnabled*/ false, /*restApiEnabled*/ true);
    QVERIFY(off->issueLoginTicket().first.isEmpty());
    off->stop();
}

void tst_WebServer::webUi_addRoutesEachLinkToItsNetwork()
{
    FakeHosterBackend hoster;
    FakeEd3kBackend ed3k;
#ifdef EMULE_HAVE_BITTORRENT
    FakeTorrentBackend bt;
    bt.nextAdd.outcome = TorrentWebAddOutcome::Added;
#endif
    auto server = startServer(true, false, eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&](WebServer& s, WebServerConfig& config) {
        s.setHosterBackend(&hoster);
        s.setEd3kBackend(&ed3k);
#ifdef EMULE_HAVE_BITTORRENT
        s.setTorrentBackend(&bt);
#endif
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));

    const QString magnet = QStringLiteral("magnet:?xt=urn:btih:") + QString(40, u'd');
    const QByteArray links = (QStringLiteral("https://files.test/a\n  ed3k://|file|x|1|") + QString(64, u'b')
                              + QStringLiteral("|/\n") + magnet + QStringLiteral("\nnot a link")).toUtf8();
    const QByteArray boundary = "----dr0p";
    const Response r = sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
                               multipartBody(boundary, {{"w", "add"}, {"ret", "hoster"}, {"links", links}},
                                             {{"files", "list.dlc", "ok"}, {"files", "x.torrent", "d4:infoe"},
                                              {"files", "readme.txt", "hello"}}),
                               "multipart/form-data; boundary=" + boundary);
    // back to the page it came from
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=hoster"));
    QVERIFY(hoster.calls.contains(QStringLiteral("add:https://files.test/a:")));
    QVERIFY(hoster.calls.contains(QStringLiteral("container:list.dlc:ok")));
    QVERIFY(ed3k.calls.contains(QStringLiteral("link:ed3k://|file|x|1|") + QString(64, u'b') + QStringLiteral("|/")));
#ifdef EMULE_HAVE_BITTORRENT
    QCOMPARE(bt.lastMagnet, magnet);
    QCOMPARE(bt.lastFile, QByteArray("d4:infoe"));
#endif
    // the next page says what happened, once
    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses));
    QVERIFY2(page.contains(QStringLiteral("id=\"ui-notice\"")), qPrintable(page.left(4000)));
    QVERIFY(page.contains(QStringLiteral("not a link eMule knows")));
    QVERIFY(page.contains(QStringLiteral("readme.txt: not a file eMule can add")));
    QVERIFY(!rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses)).contains(QStringLiteral("id=\"ui-notice\"")));

    // a ret that is not a page is ignored
    const Response bad = sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
                                 "w=add&ret=" + QUrl::toPercentEncoding(QStringLiteral("x\r\nLocation: //evil")), kForm);
    QCOMPARE(bad.headers.value(QStringLiteral("location")), QStringLiteral("?w=transfer"));
    server->stop();
}

void tst_WebServer::webUi_guestsCannotAdd()
{
    FakeHosterBackend hoster;
    auto server = startServer(true, false, eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&hoster](WebServer& s, WebServerConfig& config) {
        s.setHosterBackend(&hoster);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
        config.guestEnabled = true;
        config.guestPasswordHash = sha256Hex(QStringLiteral("guest-pw"));
    });
    const uint16 port = server->port();
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));
    QVERIFY(!guest.isEmpty());
    const QString admin = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!admin.isEmpty());
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(guest), "w=add&links=https%3A%2F%2Ffiles.test%2Fb", kForm);
    QVERIFY(hoster.calls.isEmpty());
    // one-shot notices are per session: the admin neither sees nor takes the guest's
    QVERIFY(!rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(admin)).contains(QStringLiteral("Guests cannot change anything.")));
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(guest)).contains(QStringLiteral("Guests cannot change anything.")));
    const quint32 before = m_preferences->configuredMaxDownload();
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(guest), "w=speed&maxdown=7", kForm);
    QCOMPARE(m_preferences->configuredMaxDownload(), before);
    server->stop();
}

void tst_WebServer::webUi_transferActsOnEveryTickedFile()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QStringList savedTemp = thePrefs.tempDirs();
    const auto restore = qScopeGuard([&] {
        m_downloadQueue->deleteAll();
        thePrefs.setTempDirs(savedTemp);
    });
    thePrefs.setTempDirs({temp.path()});
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const uint8 a[16] = {0x61, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const uint8 b[16] = {0x62, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    // two links in one post, as a drop sends them
    const QString links = QStringLiteral("ed2k://|file|a.bin|1000|%1|/\ned2k://|file|b.bin|1000|%2|/").arg(md4str(a), md4str(b));
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=add&links=" + QUrl::toPercentEncoding(links), kForm);
    QCOMPARE(m_downloadQueue->fileCount(), 2);

    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses));
    QVERIFY(page.contains(QStringLiteral("name=\"file\" value=\"%1\"").arg(md4str(a))));
    QVERIFY(page.contains(QStringLiteral("data-status-text=")));

    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            QStringLiteral("w=transfer&op=priohigh&file=%1&file=%2").arg(md4str(a), md4str(b)).toLatin1(), kForm);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            QStringLiteral("w=transfer&op=pause&file=%1&file=%2").arg(md4str(a), md4str(b)).toLatin1(), kForm);
    for (const auto* hash : {a, b}) {
        const PartFile* f = m_downloadQueue->fileByID(hash);
        QVERIFY(f);
        QCOMPARE(f->status(), PartFileStatus::Paused);
        QCOMPARE(f->downPriority(), kPrHigh);
    }
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            QStringLiteral("w=transfer&op=cancel&file=%1&file=%2").arg(md4str(a), md4str(b)).toLatin1(), kForm);
    QCOMPARE(m_downloadQueue->fileCount(), 0);
    server->stop();
}

void tst_WebServer::webUi_addLinksFilesIntoCategory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QStringList savedTemp = thePrefs.tempDirs();
    const QList<DownloadCategory> savedCats = m_preferences->categories();
    const auto restore = qScopeGuard([&] {
        m_downloadQueue->deleteAll();
        thePrefs.setTempDirs(savedTemp);
        m_preferences->setCategories(savedCats);
    });
    thePrefs.setTempDirs({temp.path()});
    DownloadCategory movies;
    movies.title = QStringLiteral("Movies");
    m_preferences->setCategories({DownloadCategory{}, movies});

    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));

    // the form offers the category, and "New category..."
    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=addlink").arg(ses));
    QVERIFY2(page.contains(QStringLiteral("<option value=\"1\">Movies</option>")), qPrintable(page));
    QVERIFY(page.contains(QStringLiteral("<option value=\"-1\">")));

    const uint8 a[16] = {0x71, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const uint8 b[16] = {0x72, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const uint8 c[16] = {0x73, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const auto add = [&](const uint8* hash, const QByteArray& extra) {
        const QString link = QStringLiteral("ed2k://|file|x.bin|1000|%1|/").arg(md4str(hash));
        sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
                "w=add&links=" + QUrl::toPercentEncoding(link) + extra, kForm);
        const PartFile* f = m_downloadQueue->fileByID(hash);
        return f ? int(f->category()) : -1;
    };
    QCOMPARE(add(a, "&cat=1"), 1);
    // a paste or drop sends no category: none, as before
    QCOMPARE(add(b, {}), 0);
    // "New category..." with an existing name reuses that one
    QCOMPARE(add(c, "&cat=-1&newcat=movies"), 1);
    QCOMPARE(m_preferences->categoryCount(), 2);

    // ticked search results file into it too
    clearAllSearches(*m_searchList);   // earlier tests leave the queue full
    const uint32 before = m_searchList->newSearch({}, SearchParams{});
    m_searchList->removeResults(before);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=search&tosearch=holiday&method=server", kForm);
    const uint32 id = before + 1;   // one counter; the page keeps its id to itself
    QVERIFY(m_searchList->hasSearch(id));
    const auto cleanup = qScopeGuard([&] { m_searchList->removeResults(id); });
    const uint8 d[16] = {0x74, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    auto* result = new SearchFile;
    result->setFileName(QStringLiteral("holiday.avi"));
    result->setFileSize(1000);
    result->setFileHash(d);
    result->setSearchID(id);
    m_searchList->addMetaSearchResult(id, result);
    const QString found = rawGetBody(port, QStringLiteral("/?ses=%1&w=search").arg(ses));
    QVERIFY(found.contains(QStringLiteral("holiday.avi")));
    QVERIFY(found.contains(QStringLiteral("<option value=\"1\">Movies</option>")));
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=search&cat=1&downloads=" + md4str(d).toLatin1(), kForm);
    const PartFile* picked = m_downloadQueue->fileByID(d);
    QVERIFY(picked);
    QCOMPARE(int(picked->category()), 1);
    server->stop();
}

void tst_WebServer::webUi_speedMenuSetsTheLimits()
{
    const quint32 down = m_preferences->configuredMaxDownload(), up = m_preferences->configuredMaxUpload();
    const auto restore = qScopeGuard([&] {
        m_preferences->setMaxDownload(down);
        m_preferences->setMaxUpload(up);
    });
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    Response r = sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=speed&maxdown=321&maxup=45&ret=stats", kForm);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=stats"));
    QCOMPARE(m_preferences->configuredMaxDownload(), 321u);
    QCOMPARE(m_preferences->configuredMaxUpload(), 45u);
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=stats").arg(ses)).contains(QStringLiteral("data-down=\"321\"")));
    // all or nothing
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=speed&maxdown=12&maxup=x", kForm);
    QCOMPARE(m_preferences->configuredMaxDownload(), 321u);
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=stats").arg(ses)).contains(QStringLiteral("out of range")));
    server->stop();
}

void tst_WebServer::webUi_messagesShowTheConversationEscaped()
{
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const QString peer = QString(32, u'A');
    server->noteChatMessage(peer, QStringLiteral("<b>Bob</b>"), QStringLiteral("hi <script>x</script>"), true);
    server->noteChatMessage(QString(32, u'c'), QStringLiteral("Carol"), QStringLiteral("other talk"), true);

    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=messages&peer=%2").arg(ses, peer));
    QVERIFY(page.contains(QStringLiteral("hi &lt;script&gt;x&lt;/script&gt;")));
    QVERIFY(page.contains(QStringLiteral("&lt;b&gt;Bob&lt;/b&gt;")));
    QVERIFY(!page.contains(QStringLiteral("other talk")));
    QVERIFY(page.contains(QStringLiteral("?w=messages&amp;peer=CCCCCCCCCCCCCCCCCCCCCCCCCCCCCCCC")));
    QVERIFY(page.contains(QStringLiteral("data-live=\"chat\"")));
    // the badge counts what came in
    const Response st = sendRaw(port, "GET", QStringLiteral("/ui/status?ses=%1").arg(ses));
    QCOMPARE(QJsonDocument::fromJson(st.rawBody).object().value(QStringLiteral("chatIn")).toInt(), 2);

    // nobody of that hash is connected in a test core: the page says so
    const Response r = sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
                               QString(QStringLiteral("w=messages&op=send&text=hello&peer=") + peer + QStringLiteral("&ret=messages%26peer%3D") + peer).toLatin1(), kForm);
    QCOMPARE(r.headers.value(QStringLiteral("location")), QStringLiteral("?w=messages&peer=") + peer);
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=messages&peer=%2").arg(ses, peer));
    QVERIFY(page.contains(QStringLiteral("Not sent:")));

    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), (QStringLiteral("w=messages&op=clearchat&peer=") + peer).toLatin1(), kForm);
    QVERIFY(!rawGetBody(port, QStringLiteral("/?ses=%1&w=messages&peer=%2").arg(ses, peer)).contains(QStringLiteral("hi &lt;script")));
    server->stop();
}

void tst_WebServer::webUi_friendsAddAndRemove()
{
    QTemporaryDir friendsDir;
    QVERIFY(friendsDir.isValid());
    const QString savedConfigDir = m_preferences->configDir();
    m_preferences->setConfigDir(friendsDir.path());
    const auto restore = qScopeGuard([&] { m_preferences->setConfigDir(savedConfigDir); });
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const QString hash = QStringLiteral("0123456789ABCDEF0123456789ABCDEF");
    const int before = m_friendList->count();
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            (QStringLiteral("w=messages&op=addfriend&name=Al%3Ci%3E&hash=") + hash).toLatin1(), kForm);
    QCOMPARE(m_friendList->count(), before + 1);
    QTRY_VERIFY(QFile::exists(friendsDir.filePath(QStringLiteral("emfriends.met"))));
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=messages").arg(ses)).contains(QStringLiteral("Al&lt;i&gt;")));
    // neither hash nor address: refused
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=messages&op=addfriend&name=x", kForm);
    QCOMPARE(m_friendList->count(), before + 1);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), (QStringLiteral("w=messages&op=removefriend&peer=") + hash).toLatin1(), kForm);
    QCOMPARE(m_friendList->count(), before);
    server->stop();
}

void tst_WebServer::webUi_remoteGuiScriptForAdminsWithoutToken()
{
    const QStringList savedTokens = m_preferences->ipcTokens();
    const QString savedListen = m_preferences->ipcListenAddress();
    const auto restore = qScopeGuard([&] {
        m_preferences->setIpcTokens(savedTokens);
        m_preferences->setIpcListenAddress(savedListen);
    });
    const QString secret = QStringLiteral("5ec7e70123456789abcdef");
    m_preferences->setIpcTokens({secret});
    m_preferences->setIpcListenAddress(QStringLiteral("127.0.0.1"));
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString path = QStringLiteral("/remotegui/script?ses=%1&os=%2&host=%3&port=%4");

    QCOMPARE(sendRaw(port, "GET", path.arg(QString(), QStringLiteral("linux"), QStringLiteral("a.test"), QStringLiteral("4712"))).statusCode, 401);
    const QString guest = webLogin(port, QStringLiteral("guest-pw"));
    QVERIFY(!guest.isEmpty());
    QCOMPARE(sendRaw(port, "GET", path.arg(guest, QStringLiteral("linux"), QStringLiteral("a.test"), QStringLiteral("4712"))).statusCode, 403);
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(guest)).contains(QStringLiteral("<code></code>")));

    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses));
    QVERIFY(page.contains(QStringLiteral("onclick=\"return remoteGui()\"")));
    QVERIFY(page.contains(QStringLiteral("value=\"%1\"").arg(m_preferences->ipcPort())));
    QVERIFY(page.contains(QStringLiteral("data-local=\"1\"")));
    QVERIFY(!page.contains(secret) && !page.contains(QStringLiteral("[Ipc")));
    m_preferences->setIpcListenAddress(QStringLiteral("*"));
    QVERIFY(rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(ses)).contains(QStringLiteral("data-local=\"0\"")));

    // the line the page puts the token into: start of a line, empty quotes
    for (const auto& [os, line, ext] : {std::tuple{"windows", "\n$CoreToken = ''\r\n", ".ps1"},
                                        std::tuple{"macos", "\nCORE_TOKEN=''\n", ".command"},
                                        std::tuple{"linux", "\nCORE_TOKEN=''\n", ".sh"}}) {
        const Response r = sendRaw(port, "GET", path.arg(ses, QLatin1StringView(os), QStringLiteral("%5B2001:db8::1%5D"), QStringLiteral("4799")));
        QCOMPARE(r.statusCode, 200);
        const QJsonObject o = QJsonDocument::fromJson(r.rawBody).object();
        const QString script = o.value(QStringLiteral("script")).toString();
        QCOMPARE(script.count(QLatin1StringView(line)), 1);
        QVERIFY(script.contains(QStringLiteral("'2001:db8::1'")) && script.contains(QStringLiteral("4799")));
        QVERIFY(!script.contains(secret));
        QCOMPARE(script.startsWith(QChar(0xFEFF)), os == std::string_view("windows"));
        QVERIFY(o.value(QStringLiteral("name")).toString().endsWith(QLatin1StringView(ext)));
    }
    const auto status = [&](const char* os, const char* host, const char* p) {
        return sendRaw(port, "GET", path.arg(ses, QLatin1StringView(os), QLatin1StringView(host), QLatin1StringView(p))).statusCode;
    };
    QCOMPARE(status("beos", "a.test", "4712"), 400);
    QCOMPARE(status("linux", "a%27b", "4712"), 400);
    QCOMPARE(status("linux", "", "4712"), 400);
    QCOMPARE(status("linux", "a.test", "0"), 400);
    QCOMPARE(status("linux", "a.test", "70000"), 400);
    server->stop();
}

void tst_WebServer::webUi_schedulerAddsTogglesAndRemoves()
{
    QTemporaryDir configDir;
    QVERIFY(configDir.isValid());
    const QString savedConfigDir = m_preferences->configDir();
    m_preferences->setConfigDir(configDir.path());
    Scheduler scheduler;
    theApp.scheduler = &scheduler;
    const auto restore = qScopeGuard([&] {
        theApp.scheduler = nullptr;
        m_preferences->setConfigDir(savedConfigDir);
    });
    auto server = startUsenetUi(nullptr);
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));

    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses),
            "w=scheduler&op=add&title=Night&day=8&start=23%3A00&end=06%3A30&action=2&value=50", kForm);
    QCOMPARE(scheduler.count(), 1);
    const ScheduleEntry* e = scheduler.schedule(0);
    QCOMPARE(e->title, QStringLiteral("Night"));
    QCOMPARE(e->day, ScheduleDay::MonToFri);
    QCOMPARE(e->actions[0], ScheduleAction::SetDownload);
    QCOMPARE(e->values[0], QStringLiteral("50"));
    QVERIFY(e->enabled);
    QCOMPARE(QDateTime::fromSecsSinceEpoch(e->startTime).time(), QTime(23, 0));
    QCOMPARE(QDateTime::fromSecsSinceEpoch(e->endTime).time(), QTime(6, 30));

    const QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=scheduler").arg(ses));
    QVERIFY(page.contains(QStringLiteral("Night")));
    QVERIFY(page.contains(QStringLiteral("Mon-Fri")));
    QVERIFY(page.contains(QStringLiteral("23:00 – 06:30")));
    QVERIFY(page.contains(QStringLiteral("Download Limit: 50")));

    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=scheduler&op=toggle&i=0", kForm);
    QVERIFY(!scheduler.schedule(0)->enabled);
    // unknown action, bad time: nothing added
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=scheduler&op=add&day=0&start=10%3A00&action=99", kForm);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=scheduler&op=add&day=0&start=25%3A00&action=1&value=5", kForm);
    QCOMPARE(scheduler.count(), 1);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=scheduler&op=remove&i=0", kForm);
    QCOMPARE(scheduler.count(), 0);
    sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=scheduler&op=remove&i=5", kForm);
    server->stop();
}

void tst_WebServer::webUi_ed3kDownloadsAreInTransfers()
{
    FakeEd3kBackend ed3k;
    auto server = startServer(true, false, eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&ed3k](WebServer& s, WebServerConfig& config) {
        s.setEd3kBackend(&ed3k);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    const QString transferUrl = QStringLiteral("/?ses=%1&w=transfer").arg(ses);
    const QString ed3kUrl = QStringLiteral("/?ses=%1&w=ed3k").arg(ses);
    const QString root = FakeEd3kBackend::root();

    QString page = rawGetBody(port, transferUrl);
    QVERIFY(page.contains(QStringLiteral("film.mkv")));
    QVERIFY(page.contains(QStringLiteral("name=\"file\" value=\"%1\"").arg(root)));
    QVERIFY(page.contains(QStringLiteral("data-status=\"paused\"")));
    QVERIFY(page.contains(QStringLiteral("width:25.0%")));
    QVERIFY(page.contains(QStringLiteral("<td class=\"center opt\">ed3k</td>")));
    QVERIFY(page.contains(QStringLiteral("data-live=\"dlcount\">1<")));   // the join's row is not one
    QVERIFY(!page.contains(QStringLiteral("[Download")));

    // the ed3k page: the network only
    page = rawGetBody(port, ed3kUrl);
    QVERIFY(page.contains(QStringLiteral("nav-tab active\" ><a href=\"?w=ed3k\"")));
    QVERIFY(page.contains(QStringLiteral("id=\"ui-ed3k\"")));
    QVERIFY(!page.contains(QStringLiteral("film.mkv")));
    QVERIFY(!page.contains(QStringLiteral("[Ed3k")));

    const auto act = [&](const QString& form) {
        ed3k.calls.clear();
        sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), (QStringLiteral("w=transfer&") + form).toLatin1(), kForm);
        return ed3k.calls;
    };
    const QString file = QStringLiteral("&file=") + root;
    const auto control = [&](int action, int arg) {
        return QStringList{QStringLiteral("control:%1:%2:%3").arg(root).arg(action).arg(arg)};
    };
    QCOMPARE(act(QStringLiteral("op=resume&file=nothex") + file), control(1, 0));
    QCOMPARE(act(QStringLiteral("op=stop") + file), control(0, 0));
    QCOMPARE(act(QStringLiteral("op=priohigh") + file), control(3, 2));
    QCOMPARE(act(QStringLiteral("op=cancel") + file), control(2, 0));
    QCOMPARE(act(QStringLiteral("op=category&cat=0") + file), control(4, 0));
    QCOMPARE(act(QStringLiteral("op=category&cat=99") + file), QStringList{});
    QCOMPARE(act(QStringLiteral("op=prioauto") + file), QStringList{});
    QVERIFY(rawGetBody(port, transferUrl).contains(QStringLiteral("did not take it")));
    QCOMPARE(act(QStringLiteral("op=clearcompleted")), QStringList{QStringLiteral("control::5:0")});

    // the add form files into a category
    const QList<DownloadCategory> savedCats = m_preferences->categories();
    const auto restore = qScopeGuard([&] { m_preferences->setCategories(savedCats); });
    DownloadCategory movies;
    movies.title = QStringLiteral("<b>Movies</b>");
    m_preferences->setCategories({DownloadCategory{}, movies});
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=addlink").arg(ses));
    QVERIFY(page.contains(QStringLiteral("<option value=\"1\">&lt;b&gt;Movies&lt;/b&gt;</option>")));
    QVERIFY(page.contains(QStringLiteral("name=\"newcat\"")) && !page.contains(QStringLiteral("[Category")));
    const auto add = [&](const QByteArray& extra) {
        ed3k.lastCategory = -1;
        sendRaw(port, "POST", QStringLiteral("/?ses=%1").arg(ses), "w=add&links=ed3k%3Afile%3Fb3%3Dx" + extra, kForm);
        return ed3k.lastCategory;
    };
    QCOMPARE(add("&cat=1"), 1);
    QCOMPARE(add("&cat=0&newcat=stale"), 0);
    QCOMPARE(add("&cat=9"), 0);
    QCOMPARE(add("&cat=-1&newcat=" + QUrl::toPercentEncoding(QStringLiteral("<B>movies</B>"))), 1);
    QCOMPARE(m_preferences->categoryCount(), 2);

    ed3k.on = false;
    QVERIFY(rawGetBody(port, ed3kUrl).contains(QStringLiteral("ed3k is off.")));
    QVERIFY(!rawGetBody(port, transferUrl).contains(QStringLiteral("film.mkv")));
    server->stop();
}

void tst_WebServer::restUsenetListNeedsKeyAndReturnsRows()
{
    FakeUsenetBackend fake;
    m_webServer->setUsenetBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setUsenetBackend(nullptr); });

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/usenet"), {}, /*includeAuth*/ false).statusCode, 401);

    Response r = sendRequest("GET", QStringLiteral("/api/v1/usenet"));
    QCOMPARE(r.statusCode, 200);
    const QJsonArray rows = r.json.object().value(QStringLiteral("items")).toArray();
    QCOMPARE(rows.size(), 2);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 2);
    const QJsonObject a = rows.at(0).toObject();
    QCOMPARE(a.value(QStringLiteral("id")).toString(), QStringLiteral("item-a"));
    QVERIFY(a.contains(QStringLiteral("speed")));
    QCOMPARE(a.value(QStringLiteral("files")).toArray().size(), 2);

    r = sendRequest("GET", QStringLiteral("/api/v1/usenet?category=2"));
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().size(), 1);
}

void tst_WebServer::restUsenetStatsIsNotShadowedByItemRoute()
{
    FakeUsenetBackend fake;
    m_webServer->setUsenetBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setUsenetBackend(nullptr); });

    Response r = sendRequest("GET", QStringLiteral("/api/v1/usenet/stats"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("count")).toInt(), 2);
    QCOMPARE(r.json.object().value(QStringLiteral("active")).toInt(), 1);
    QCOMPARE(r.json.object().value(QStringLiteral("rate")).toInt(), 1234);
    QVERIFY(!fake.calls.contains(QStringLiteral("details:stats")));

    r = sendRequest("GET", QStringLiteral("/api/v1/usenet/item-a"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toString(), QStringLiteral("item-a"));
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/usenet/nope")).statusCode, 404);

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/usenet/item-a/0/entries")).statusCode, 200);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/usenet/item-a/x/entries")).statusCode, 400);
}

void tst_WebServer::restUsenetItemActionsAndErrors()
{
    FakeUsenetBackend fake;
    m_webServer->setUsenetBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setUsenetBackend(nullptr); });

    Response r = sendRequest("POST", QStringLiteral("/api/v1/usenet/item-a/pause"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toString(), QStringLiteral("item-a"));
    QVERIFY(fake.calls.contains(QStringLiteral("pause:item-a")));

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/item-a/resume")).statusCode, 200);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/item-a/check")).statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("check:item-a")));

    // The queue refusing is a conflict with the release's state, not a bad request.
    fake.pauseResult = false;
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/item-a/pause")).statusCode, 409);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/nope/resume")).statusCode, 404);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/item-a/explode")).statusCode, 400);

    r = sendRequest("POST", QStringLiteral("/api/v1/usenet/categories/1/pause"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("affected")).toInt(), 1);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/categories/9/resume")).statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/categories/1/explode")).statusCode, 400);

    // The whole engine, on literal routes an item id can never shadow.
    r = sendRequest("POST", QStringLiteral("/api/v1/usenet/pause"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.enginePaused);
    QVERIFY(sendRequest("GET", QStringLiteral("/api/v1/usenet/stats"))
                .json.object().value(QStringLiteral("paused")).toBool());
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/resume")).statusCode, 200);
    QVERIFY(!fake.enginePaused);
}

void tst_WebServer::restUsenetPatchAndDelete()
{
    FakeUsenetBackend fake;
    m_webServer->setUsenetBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setUsenetBackend(nullptr); });

    Response r = sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                             QByteArrayLiteral("{\"priority\":2,\"category\":1,\"password\":\"x\"}"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("priority:item-a:2")));
    QVERIFY(fake.calls.contains(QStringLiteral("category:item-a:1")));
    QVERIFY(fake.calls.contains(QStringLiteral("password:item-a:x")));

    // Validated before anything applies: the good priority must not land beside the bad category.
    const qsizetype before = fake.calls.size();
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                         QByteArrayLiteral("{\"priority\":-1,\"category\":9}")).statusCode, 400);
    QCOMPARE(fake.calls.size(), before);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                         QByteArrayLiteral("{\"priority\":5}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                         QByteArrayLiteral("{}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/usenet/nope"),
                         QByteArrayLiteral("{\"priority\":1}")).statusCode, 404);

    // Which files download: indices, both directions in one body.
    r = sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                    QByteArrayLiteral("{\"skipFiles\":[2,3],\"unskipFiles\":[1]}"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("skip:item-a:2,3")));
    QVERIFY(fake.calls.contains(QStringLiteral("unskip:item-a:1")));
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                         QByteArrayLiteral("{\"skipFiles\":[]}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/usenet/item-a"),
                         QByteArrayLiteral("{\"skipFiles\":[\"x\"]}")).statusCode, 400);

    // Destructive: nothing happens without the confirmation.
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/usenet/item-a?deleteFiles=true")).statusCode, 400);
    QVERIFY(!fake.calls.contains(QStringLiteral("remove:item-a:true")));
    r = sendRequest("DELETE", QStringLiteral("/api/v1/usenet/item-a?deleteFiles=true&confirm=true"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("remove:item-a:true")));
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/usenet/nope?confirm=true")).statusCode, 404);
}

void tst_WebServer::restUsenetAddRawAndUrl()
{
    FakeUsenetBackend fake;
    m_webServer->setUsenetBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setUsenetBackend(nullptr); });

    fake.nextAdd.itemId = QStringLiteral("new-2");
    fake.nextAdd.outcome = UsenetWebAddOutcome::Added;
    Response r = sendRaw(m_port, QByteArrayLiteral("POST"),
                         QStringLiteral("/api/v1/usenet?name=A.nzb&priority=-1"),
                         QByteArrayLiteral("<nzb/>"), QByteArrayLiteral("application/x-nzb"),
                         {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toString(), QStringLiteral("new-2"));
    QCOMPARE(fake.lastName, QStringLiteral("A.nzb"));
    QCOMPARE(fake.lastOptions.priority, -1);

    // A JSON link: the reply waits for the (fake) fetch, and 409 carries the outcome.
    fake.nextAdd = {};
    fake.nextAdd.outcome = UsenetWebAddOutcome::AlreadyDownloaded;
    r = sendRequest("POST", QStringLiteral("/api/v1/usenet"),
                    QByteArrayLiteral("{\"url\":\"https://x.test/b.nzb\",\"category\":1,\"force\":true}"));
    QCOMPARE(r.statusCode, 409);
    QCOMPARE(r.json.object().value(QStringLiteral("outcome")).toInt(), 4);
    QCOMPARE(fake.lastUrl, QStringLiteral("https://x.test/b.nzb"));
    QCOMPARE(fake.lastOptions.category, 1);
    QVERIFY(fake.lastOptions.force);

    fake.nextAdd.busy = true;
    fake.nextAdd.outcome = UsenetWebAddOutcome::Invalid;
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet"),
                         QByteArrayLiteral("{\"url\":\"https://x.test/c.nzb\"}")).statusCode, 429);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet"),
                         QByteArrayLiteral("{\"category\":1}")).statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet"), {}, /*includeAuth*/ false).statusCode, 401);
}

void tst_WebServer::restUsenetWithoutBackendIs503()
{
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/usenet")).statusCode, 503);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/usenet/stats")).statusCode, 503);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/x/pause")).statusCode, 503);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/clear-completed")).statusCode, 503);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet"),
                         QByteArrayLiteral("{\"url\":\"https://x.test/a.nzb\"}")).statusCode, 503);
}

void tst_WebServer::restUsenetClearCompletedAndInspect()
{
    FakeUsenetBackend fake;
    m_webServer->setUsenetBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setUsenetBackend(nullptr); });

    Response r = sendRequest("POST", QStringLiteral("/api/v1/usenet/clear-completed"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("removed")).toInt(), 1);
    QVERIFY(fake.calls.contains(QStringLiteral("clearcompleted")));

    // Nothing is queued: the files come back, the queue does not grow
    const auto key = QList<std::pair<QByteArray, QByteArray>>{{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}};
    r = sendRaw(m_port, QByteArrayLiteral("POST"), QStringLiteral("/api/v1/usenet/inspect?name=A.nzb"),
                QByteArrayLiteral("<nzb/>"), QByteArrayLiteral("application/x-nzb"), key);
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("name")).toString(), QStringLiteral("A.nzb"));
    QCOMPARE(r.json.object().value(QStringLiteral("files")).toArray().size(), 1);
    QCOMPARE(fake.rows.size(), 2);
    r = sendRaw(m_port, QByteArrayLiteral("POST"), QStringLiteral("/api/v1/usenet/inspect"),
                QByteArrayLiteral("junk"), QByteArrayLiteral("application/x-nzb"), key);
    QCOMPARE(r.statusCode, 400);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject()
                 .value(QStringLiteral("message")).toString(), QStringLiteral("Not an NZB"));
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/usenet/inspect")).statusCode, 400);

    // Literal routes an id never shadows
    QVERIFY(!fake.calls.contains(QStringLiteral("details:clear-completed")));
    QVERIFY(!fake.calls.contains(QStringLiteral("details:inspect")));
}

void tst_WebServer::restHosterRoutes()
{
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/hoster")).statusCode, 503);

    FakeHosterBackend fake;
    m_webServer->setHosterBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setHosterBackend(nullptr); });

    Response r = sendRequest("GET", QStringLiteral("/api/v1/hoster"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 3);
    const QJsonObject first = r.json.object().value(QStringLiteral("items")).toArray().at(0).toObject();
    QCOMPARE(first.value(QStringLiteral("state")).toString(), QStringLiteral("downloading"));
    QCOMPARE(first.value(QStringLiteral("id")).toInt(), 7);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster"), "{}").statusCode, 400);
    r = sendRequest("POST", QStringLiteral("/api/v1/hoster"),
                    "{\"links\":[\"https://files.test/a\",\" https://files.test/b \"],\"package\":\"Pack\"}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("added")).toInt(), 2);
    QVERIFY(fake.calls.contains(QStringLiteral("add:https://files.test/a\nhttps://files.test/b:Pack")));

    // filters, shared by every download list
    const auto total = [this](const char* query) {
        return sendRequest("GET", QStringLiteral("/api/v1/hoster?") + QLatin1StringView(query)).json.object()
            .value(QStringLiteral("total")).toInt(-1);
    };
    QCOMPARE(total("state=downloading"), 1);   // bytes arrive, not just the state
    QCOMPARE(total("state=failed"), 1);
    QCOMPARE(total("query=mkv%20CLIP"), 1);
    QCOMPARE(total("query=mkv%20other"), 0);
    QCOMPARE(total("category=3"), 0);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/hoster?state=odd")).statusCode, 400);

    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/hoster/7"), "{\"category\":0}").statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("category:7:0")));
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/hoster/8"), "{\"category\":0}").statusCode, 404);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/hoster/7"), "{\"category\":4000}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster"),
                         "{\"link\":\"https://files.test/c\",\"category\":4000}").statusCode, 400);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/pause")).statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("pause:7")));
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/8/retry")).statusCode, 404);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/explode")).statusCode, 400);
    // priority: the item's own; package: none here; out of range refused
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/priority"), "{\"priority\":-2}").statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("priority::7:-2")));
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/priority"), "{\"priority\":1,\"package\":true}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/priority"), "{\"priority\":5}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/99/priority"), "{\"priority\":1}").statusCode, 404);

    // destructive: nothing without the confirmation
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/remove"), "{\"deleteFile\":true}").statusCode, 400);
    QVERIFY(!fake.calls.contains(QStringLiteral("delete:7")));
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/remove"),
                         "{\"deleteFile\":true,\"confirm\":true}").statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("delete:7")));

    r = sendRequest("POST", QStringLiteral("/api/v1/hoster/container"),
                    QJsonDocument(QJsonObject{{QStringLiteral("data"), QString::fromLatin1(QByteArray("dlc-bytes").toBase64())},
                          {QStringLiteral("fileName"), QStringLiteral("links.dlc")}}).toJson());
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("added")).toInt(), 3);
    QVERIFY(fake.calls.contains(QStringLiteral("container:links.dlc:dlc-bytes")));
    r = sendRequest("POST", QStringLiteral("/api/v1/hoster/container"),
                    QJsonDocument(QJsonObject{{QStringLiteral("data"), QString::fromLatin1(QByteArray("bad").toBase64())},
                          {QStringLiteral("fileName"), QStringLiteral("links.dlc")}}).toJson());
    QCOMPARE(r.statusCode, 422);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/container"),
                         "{\"data\":\"!!!!\",\"fileName\":\"links.dlc\"}").statusCode, 400);
}

void tst_WebServer::restHosterProxyRoutes()
{
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/hoster-proxy/cache")).statusCode, 503);
    FakeHosterBackend fake;
    m_webServer->setHosterBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setHosterBackend(nullptr); });

    Response r = sendRequest("GET", QStringLiteral("/api/v1/hoster"));
    const QJsonArray rows = r.json.object().value(QStringLiteral("items")).toArray();
    QCOMPARE(rows.at(1).toObject().value(QStringLiteral("linkLooksPrivate")).toBool(true), false);
    QCOMPARE(rows.at(2).toObject().value(QStringLiteral("linkLooksPrivate")).toBool(), true);
    QCOMPARE(rows.at(2).toObject().value(QStringLiteral("unverified")).toBool(), true);

    // spends credits: nothing without the confirmation
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/proxy"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/99/proxy"), "{\"confirm\":true}").statusCode, 404);
    r = sendRequest("POST", QStringLiteral("/api/v1/hoster/9/proxy"), "{\"confirm\":true}");
    QCOMPARE(r.statusCode, 409);
    QVERIFY(r.json.object().value(QStringLiteral("linkLooksPrivate")).toBool());
    QVERIFY(fake.calls.isEmpty());
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/9/proxy"),
                         "{\"confirm\":true,\"allowPrivateLink\":true}").statusCode, 200);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/proxy"), "{\"confirm\":true}").statusCode, 200);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/8/proxy"), "{\"confirm\":true}").statusCode, 409);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/proxy/stop"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/hoster/7/proxy/stop"), "{\"confirm\":true}").statusCode, 200);
    QCOMPARE(fake.calls, (QStringList{QStringLiteral("proxy:9:1"), QStringLiteral("proxy:7:1"), QStringLiteral("proxy:8:1"),
                                      QStringLiteral("proxy:7:0")}));

    r = sendRequest("GET", QStringLiteral("/api/v1/hoster/9/proxy"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("phase")).toString(), QStringLiteral("verifying"));
    QCOMPARE(r.json.object().value(QStringLiteral("proxies")).toArray().size(), 1);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/hoster/7/proxy")).statusCode, 404);

    r = sendRequest("GET", QStringLiteral("/api/v1/hoster-proxy/cache"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("used")).toInt(), 200);
    fake.calls.clear();
    const QString blob = QStringLiteral("/api/v1/hoster-proxy/cache/") + QString(64, QLatin1Char('c'));
    QCOMPARE(sendRequest("POST", blob + QStringLiteral("/seed"), "{\"size\":200,\"on\":false}").statusCode, 200);
    QCOMPARE(sendRequest("POST", blob + QStringLiteral("/seed"), "{\"size\":201,\"on\":true}").statusCode, 409);
    QCOMPARE(sendRequest("POST", blob + QStringLiteral("/remove"), "{\"size\":200}").statusCode, 400);
    QCOMPARE(sendRequest("POST", blob + QStringLiteral("/remove"), "{\"size\":200,\"confirm\":true}").statusCode, 200);
    QCOMPARE(sendRequest("POST", blob + QStringLiteral("/export"), "{\"size\":200,\"folder\":\"/x\"}").statusCode, 200);
    QCOMPARE(fake.calls, (QStringList{QStringLiteral("cache:3:cc:200:"), QStringLiteral("cache:2:cc:201:"),
                                      QStringLiteral("cache:1:cc:200:"), QStringLiteral("cache:4:cc:200:/x")}));
}

void tst_WebServer::restEd3kRoutes()
{
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/ed3k/downloads")).statusCode, 503);
    const QString creditPeers = QStringLiteral("/api/v1/ed3k/credit-peers");
    QCOMPARE(sendRequest("GET", creditPeers).statusCode, 503);
    const QString nodes = QStringLiteral("/api/v1/ed3k/nodes");
    QCOMPARE(sendRequest("GET", nodes).statusCode, 503);

    FakeEd3kBackend fake;
    m_webServer->setEd3kBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setEd3kBackend(nullptr); });
    const QString root = FakeEd3kBackend::root();
    const QString item = QStringLiteral("/api/v1/ed3k/downloads/") + root;

    QCOMPARE(sendRequest("GET", nodes, {}, false).statusCode, 401);
    const QJsonArray contacts = sendRequest("GET", nodes).json.object().value(QStringLiteral("items")).toArray();
    QCOMPARE(contacts.size(), 1);
    QCOMPARE(contacts.at(0).toObject().value(QStringLiteral("family")).toInt(), 6);
    QVERIFY(sendRequest("GET", creditPeers, {}, false).statusCode == 401);
    const QJsonArray peers = sendRequest("GET", creditPeers).json.object().value(QStringLiteral("items")).toArray();
    QCOMPARE(peers.size(), 1);
    QCOMPARE(peers.at(0).toObject().value(QStringLiteral("address")).toString(), QStringLiteral("0x01"));

    Response r = sendRequest("GET", QStringLiteral("/api/v1/ed3k/downloads"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 1);
    const QJsonObject row = r.json.object().value(QStringLiteral("items")).toArray().at(0).toObject();
    QCOMPARE(row.value(QStringLiteral("state")).toString(), QStringLiteral("paused"));
    QCOMPARE(row.value(QStringLiteral("priority")).toString(), QStringLiteral("high"));
    QVERIFY(!row.contains(QStringLiteral("blocks")));

    QCOMPARE(sendRequest("GET", item).statusCode, 200);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/ed3k/downloads/") + QString(64, QLatin1Char('b'))).statusCode, 404);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/ed3k/downloads/xyz")).statusCode, 400);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/ed3k/downloads"), "{\"link\":\"http://x.test\"}").statusCode, 400);
    r = sendRequest("POST", QStringLiteral("/api/v1/ed3k/downloads"), "{\"links\":[\"ed3k:file:x\",\"nope\"]}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("added")).toInt(), 1);

    QCOMPARE(sendRequest("POST", item + QStringLiteral("/pause")).statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("control:%1:0:0").arg(root)));

    r = sendRequest("PATCH", item, "{\"name\":\"new.mkv\",\"priority\":\"veryHigh\",\"category\":2}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("rename:%1:new.mkv").arg(root)));
    QVERIFY(fake.calls.contains(QStringLiteral("control:%1:3:3").arg(root)));
    QVERIFY(fake.calls.contains(QStringLiteral("control:%1:4:2").arg(root)));
    QCOMPARE(sendRequest("PATCH", item, "{\"name\":\"a/b\"}").statusCode, 409);
    QCOMPARE(sendRequest("PATCH", item, "{}").statusCode, 400);

    QCOMPARE(sendRequest("POST", item + QStringLiteral("/move"), "{\"folder\":\"/tmp/x\"}").statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("move:%1:/tmp/x").arg(root)));

    QCOMPARE(sendRequest("POST", item + QStringLiteral("/cancel")).statusCode, 400);
    QCOMPARE(sendRequest("POST", item + QStringLiteral("/cancel"), "{\"confirm\":true}").statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("control:%1:2:0").arg(root)));

    fake.on = false;
    QCOMPARE(sendRequest("GET", item).statusCode, 503);
}

void tst_WebServer::restIndexerRoutes()
{
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/indexer/searches")).statusCode, 503);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/indexers")).statusCode, 200);

    FakeIndexerBackend fake;
    m_webServer->setIndexerBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setIndexerBackend(nullptr); });
    const QString base = QStringLiteral("/api/v1/indexer/searches");

    Response r = sendRequest("POST", base, "{\"query\":\"linux iso\",\"indexers\":[\"a\",\"b\"]}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toInt(), 7);
    QVERIFY(fake.calls.contains(QStringLiteral("start:linux iso:0:search:a,b")));
    QCOMPARE(sendRequest("POST", base, "{\"query\":\"x\",\"network\":\"torrent\"}").statusCode, 409);
    QCOMPARE(sendRequest("POST", base, "{\"query\":\"x\",\"network\":\"ed2k\"}").statusCode, 400);

    r = sendRequest("GET", base);
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 1);
    QCOMPARE(sendRequest("GET", base + QStringLiteral("/7")).statusCode, 200);
    QCOMPARE(sendRequest("GET", base + QStringLiteral("/8")).statusCode, 404);

    r = sendRequest("GET", base + QStringLiteral("/7/results"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().at(0).toObject()
                 .value(QStringLiteral("title")).toString(), QStringLiteral("Some.Release"));

    r = sendRequest("POST", base + QStringLiteral("/7/download"), "{\"result\":\"ix:1\",\"priority\":1,\"paused\":true}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("target")).toString(), QStringLiteral("usenet"));
    QVERIFY(fake.calls.contains(QStringLiteral("grab:7:ix:1:0:1:1")));
    r = sendRequest("POST", base + QStringLiteral("/7/download"), "{\"result\":\"dup\"}");
    QCOMPARE(r.statusCode, 409);
    QCOMPARE(r.json.object().value(QStringLiteral("outcome")).toInt(), 4);
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/7/download"), "{\"result\":\"gone\"}").statusCode, 502);
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/7/download"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/7/download"), "{\"result\":\"x\",\"category\":999}").statusCode, 400);
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/8/download"), "{\"result\":\"x\"}").statusCode, 404);

    QCOMPARE(sendRequest("POST", base + QStringLiteral("/7/stop")).statusCode, 200);
    QCOMPARE(sendRequest("DELETE", base + QStringLiteral("/7")).statusCode, 200);
    QCOMPARE(sendRequest("DELETE", base + QStringLiteral("/8")).statusCode, 404);
}

void tst_WebServer::restIndexerAccounts()
{
    const QList<IndexerConfig> before = thePrefs.indexers();
    const auto restore = qScopeGuard([this, before] {
        thePrefs.setIndexers(before);
        m_webServer->setIndexerBackend(nullptr);
    });
    thePrefs.setIndexers({});
    const QString list = QStringLiteral("/api/v1/indexers");
    QCOMPARE(sendRequest("POST", list, "{\"name\":\"a\",\"url\":\"https://a.example\"}").statusCode, 503);

    FakeIndexerBackend fake;
    m_webServer->setIndexerBackend(&fake);

    Response r = sendRequest("POST", list,
        "{\"name\":\"Prowl\",\"url\":\"https://p.example\",\"network\":\"both\",\"apiKey\":\"k1\"}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("network")).toString(), QStringLiteral("both"));
    QVERIFY(r.json.object().value(QStringLiteral("hasApiKey")).toBool());
    QVERIFY(!r.json.object().contains(QStringLiteral("apiKey")));
    QCOMPARE(sendRequest("POST", list, "{\"name\":\"prowl\",\"url\":\"https://x.example\"}").statusCode, 409);
    QCOMPARE(sendRequest("POST", list, "{\"name\":\"B\",\"url\":\"https://bad.example\"}").statusCode, 422);
    QCOMPARE(sendRequest("POST", list, "{\"name\":\"B\"}").statusCode, 400);
    QCOMPARE(sendRequest("POST", list,
        "{\"name\":\"Tz\",\"url\":\"https://t.example\",\"network\":\"torznab\",\"enabled\":false}").statusCode, 200);

    r = sendRequest("GET", list);
    QCOMPARE(r.json.array().size(), 2);
    QCOMPARE(r.json.array().at(1).toObject().value(QStringLiteral("network")).toString(), QStringLiteral("torrent"));
    QVERIFY(!r.json.array().at(1).toObject().value(QStringLiteral("enabled")).toBool());

    // omitted key kept, rename, enable
    r = sendRequest("PATCH", list + QStringLiteral("/Tz"), "{\"enabled\":true,\"newName\":\"Torz\"}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("enabled")).toBool());
    // the key stays with its server: a path edit keeps it, another scheme, host or port drops it
    const auto patchProwl = [&](const char* body) {
        return sendRequest("PATCH", list + QStringLiteral("/Prowl"), body).statusCode;
    };
    QCOMPARE(patchProwl("{\"url\":\"https://P.example:443/x/api\"}"), 200);
    QCOMPARE(thePrefs.indexers().at(0).apiKey, QStringLiteral("k1"));
    for (const char* other : {"{\"url\":\"https://p2.example/x/api\"}", "{\"url\":\"http://p.example/x/api\"}",
                              "{\"url\":\"https://p.example:8443/x/api\"}"}) {
        QCOMPARE(patchProwl(other), 200);
        QVERIFY2(thePrefs.indexers().at(0).apiKey.isEmpty(), other);
        QCOMPARE(patchProwl("{\"url\":\"https://p.example\",\"apiKey\":\"k1\"}"), 200);
        QCOMPARE(thePrefs.indexers().at(0).apiKey, QStringLiteral("k1"));
    }
    QCOMPARE(sendRequest("PATCH", list + QStringLiteral("/Prowl"), "{\"newName\":\"torz\"}").statusCode, 409);
    QCOMPARE(sendRequest("PATCH", list + QStringLiteral("/nope"), "{\"enabled\":true}").statusCode, 404);
    r = sendRequest("PATCH", list + QStringLiteral("/Prowl"), "{\"apiKey\":\"\"}");
    QVERIFY(!r.json.object().value(QStringLiteral("hasApiKey")).toBool());
    QCOMPARE(sendRequest("PATCH", list + QStringLiteral("/Prowl"), "{\"apiKey\":\"k2\"}").statusCode, 200);

    // test: stored account; the stored key never goes to another URL
    r = sendRequest("POST", list + QStringLiteral("/test"), "{\"name\":\"Prowl\"}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("ok")).toBool());
    QCOMPARE(fake.tested.apiKey, QStringLiteral("k2"));
    QCOMPARE(sendRequest("POST", list + QStringLiteral("/test"),
                         "{\"name\":\"Prowl\",\"url\":\"https://evil.example\"}").statusCode, 200);
    QVERIFY(fake.tested.apiKey.isEmpty());
    r = sendRequest("POST", list + QStringLiteral("/test"), "{\"url\":\"https://down.example\",\"apiKey\":\"z\"}");
    QCOMPARE(r.statusCode, 200);
    QVERIFY(!r.json.object().value(QStringLiteral("ok")).toBool());
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toString(), QStringLiteral("connection refused"));
    QCOMPARE(sendRequest("POST", list + QStringLiteral("/test"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", list + QStringLiteral("/test"), "{\"name\":\"nope\"}").statusCode, 404);

    QCOMPARE(sendRequest("DELETE", list + QStringLiteral("/torz")).statusCode, 200);
    QCOMPARE(sendRequest("DELETE", list + QStringLiteral("/torz")).statusCode, 404);
    QCOMPARE(sendRequest("GET", list).json.array().size(), 1);

    r = sendRequest("GET", QStringLiteral("/api/v1/capabilities"));
    const QJsonArray ops = r.json.object().value(QStringLiteral("operations")).toArray();
    for (const char* id : {"indexers.add", "indexers.edit", "indexers.delete", "indexers.test"})
        QVERIFY2(ops.contains(QString::fromLatin1(id)), id);
}

void tst_WebServer::restSharedEditChecksInput()
{
    const QString item = QStringLiteral("/api/v1/shared/") + QString(32, QLatin1Char('0'));
    QCOMPARE(sendRequest("PATCH", item, "{}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{\"priority\":\"urgent\"}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{\"rating\":9}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{\"priority\":\"high\"}").statusCode, 404);
    QCOMPARE(sendRequest("PATCH", item, "{\"powerShare\":\"max\"}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{\"powerShare\":\"on\"}").statusCode, 404);
}

void tst_WebServer::restSharedHashingAndSimilar()
{
    Response r = sendRequest("GET", QStringLiteral("/api/v1/shared/hashing"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("items")).isArray());
    QVERIFY(r.json.object().contains(QStringLiteral("failed")));
    QVERIFY(r.json.object().contains(QStringLiteral("pausedVolumes")));

    r = sendRequest("POST", QStringLiteral("/api/v1/shared/hashing/retry"), "{}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("queued")).toInt(-1), 0);

    // name is required; hash is 32 hex
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/shared/similar")).statusCode, 400);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/shared/similar?name=x&hash=12")).statusCode, 400);
    r = sendRequest("GET", QStringLiteral("/api/v1/shared/similar?name=some%20movie%202024"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("items")).isArray());
}

void tst_WebServer::restMediaInfo()
{
    // Matroska: an Italian audio and an English subtitle track
    const auto ebml = [](quint32 id, const QByteArray& body) -> QByteArray {
        QByteArray out;
        for (int shift = 24; shift >= 0; shift -= 8)
            if (const char b = char(id >> shift); !out.isEmpty() || b != 0)
                out += b;
        const auto size = quint32(0x4000 | body.size());
        return out + char(size >> 8) + char(size & 0xFF) + body;
    };
    const QByteArray tracks =
        ebml(0xAE, ebml(0x83, QByteArray(1, 1)) + ebml(0x86, "V_MPEG4/ISO/AVC"))
        + ebml(0xAE, ebml(0x83, QByteArray(1, 2)) + ebml(0x86, "A_AC3") + ebml(0x22B59C, "ita"))
        + ebml(0xAE, ebml(0x83, QByteArray(1, 17)) + ebml(0x86, "S_TEXT/UTF8") + ebml(0x22B59C, "eng"));
    const QByteArray mkv = ebml(0x1A45DFA3, ebml(0x4282, "matroska"))
        + ebml(0x18538067, ebml(0x1654AE6B, tracks) + ebml(0x1F43B675, QByteArray(9000, 'x')));
    QTemporaryDir dir;
    // spread over two volumes behind 10 bytes of archive header each
    const qsizetype cut = 60;
    for (const auto& [name, data] : {std::pair{QStringLiteral("a"), mkv.left(cut)}, {QStringLiteral("b"), mkv.mid(cut)}}) {
        QFile f(dir.filePath(name));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(10, '#') + data);
    }

    const QString path = QStringLiteral("/api/v1/media/torrent/abc");
    m_webServer->setBtStreamResolver({});
    QCOMPARE(sendRequest("GET", path).statusCode, 503);

    UsenetStreamSource answer;
    bool fetched = false;
    m_webServer->setBtStreamResolver([&](const QString&, int, qint64, bool fetch) {
        fetched = fetch;
        return answer;
    });
    const auto clear = qScopeGuard([this] { m_webServer->setBtStreamResolver({}); });
    QCOMPARE(sendRequest("GET", path).statusCode, 404);

    answer.found = true;
    answer.fileName = QStringLiteral("film.mkv");
    answer.totalSize = mkv.size();
    answer.pieces = {{dir.filePath(QStringLiteral("a")), 0, 10, cut},
                     {dir.filePath(QStringLiteral("b")), cut, 10, mkv.size() - cut}};
    Response r = sendRequest("GET", path);
    QCOMPARE(r.statusCode, 200);
    QJsonObject o = r.json.object();
    QCOMPARE(o[QStringLiteral("status")].toString(), QStringLiteral("insufficientData"));
    QVERIFY(o[QStringLiteral("waiting")].toBool());
    QVERIFY(fetched);
    r = sendRequest("GET", path + QStringLiteral("?fetch=false"));
    QVERIFY(!fetched);
    QVERIFY(!r.json.object()[QStringLiteral("waiting")].toBool());

    answer.availableEnd = mkv.size();
    answer.complete = true;
    o = sendRequest("GET", path).json.object();
    QCOMPARE(o[QStringLiteral("status")].toString(), QStringLiteral("ok"));
    QCOMPARE(o[QStringLiteral("format")].toString(), QStringLiteral("Matroska"));
    QCOMPARE(o[QStringLiteral("video")].toArray().size(), 1);
    QCOMPARE(o[QStringLiteral("audio")][0][QStringLiteral("languageName")].toString(), QStringLiteral("Italian"));
    QCOMPARE(o[QStringLiteral("subtitles")][0][QStringLiteral("language")].toString(), QStringLiteral("eng"));
    QCOMPARE(o[QStringLiteral("subtitles")][0][QStringLiteral("codec")].toString(), QStringLiteral("srt"));

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/media/ed2k/12")).statusCode, 400);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/media/ed2k/") + QString(32, QLatin1Char('0'))).statusCode, 404);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/media/ftp/1")).statusCode, 400);
}

void tst_WebServer::restMoveAnyNetwork()
{
    m_webServer->setApiBackend(&m_apiBackend);
    m_apiBackend.calls.clear();
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/move/usenet/x1"), "{\"folder\":\"/nas\"}").statusCode, 200);
    QVERIFY(m_apiBackend.calls.contains(QStringLiteral("move:usenet:x1:/nas")));
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/move/torrent/bad"), "{\"folder\":\"/nas\"}").statusCode, 409);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/move/torrent/x1"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/move/ftp/x1"), "{\"folder\":\"/nas\"}").statusCode, 400);
}

void tst_WebServer::restSharedRemoveNeedsConfirm()
{
    const QString item = QStringLiteral("/api/v1/shared/") + QString(32, QLatin1Char('0'));
    QCOMPARE(sendRequest("DELETE", item + QStringLiteral("?deleteFile=true")).statusCode, 400);
    QCOMPARE(sendRequest("DELETE", item + QStringLiteral("?deleteFile=true&confirm=true")).statusCode, 404);
    // the list's filters
    const Response r = sendRequest("GET", QStringLiteral("/api/v1/shared?query=no-such-file&fileType=Video"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(-1), 0);
}

void tst_WebServer::searchRowsTellMediaNamesAndComments()
{
    SearchFile file;
    QJsonObject row = toJson(file);
    for (const char* key : {"media", "names", "comments", "rating", "notesSearchRunning"})
        QVERIFY2(!row.contains(QLatin1StringView(key)), key);

    SearchFile other;
    other.setFileName(QStringLiteral("other.avi"));
    file.addListChild(&other);
    file.addTagUnique(Tag(static_cast<uint8>(FT_MEDIA_LENGTH), uint32{5400}));
    file.addTagUnique(Tag(static_cast<uint8>(FT_MEDIA_CODEC), QStringLiteral("xvid")));
    file.addKadNote(QByteArray(16, 'p'), 5, QStringLiteral("good"));
    file.setKadCommentSearchRunning(true);
    row = toJson(file);
    QCOMPARE(row[QStringLiteral("media")][QStringLiteral("length")].toInt(), 5400);
    QCOMPARE(row[QStringLiteral("media")][QStringLiteral("codec")].toString(), QStringLiteral("xvid"));
    QCOMPARE(row[QStringLiteral("names")].toArray(), QJsonArray{QStringLiteral("other.avi")});
    QCOMPARE(row[QStringLiteral("comments")][0][QStringLiteral("comment")].toString(), QStringLiteral("good"));
    QVERIFY(row[QStringLiteral("notesSearchRunning")].toBool());
}

void tst_WebServer::restKnownHashes()
{
    const QString path = QStringLiteral("/api/v1/known");
    const QString md4(32, u'a'), v1(40, u'b'), root(64, u'c'), v2(64, u'd'), none(64, u'e');
    m_apiBackend.known = {{md4.toUpper(), 1},
                          {QStringLiteral("bt:v1:") + v1.toUpper(), 3},
                          {root.toUpper(), 4},
                          {QStringLiteral("bt:v2:") + v2.toUpper(), 4}};
    const QStringList sent{md4, v1, root, v2, none, QStringLiteral("bt:v1:") + v1,
                           QStringLiteral("ed3k:") + v2, QStringLiteral("ed2k:") + v1, QStringLiteral("xyz")};
    const Response r = sendRequest("POST", path, QJsonDocument(QJsonObject{
        {QStringLiteral("hashes"), QJsonArray::fromStringList(sent)}}).toJson());
    m_apiBackend.known.clear();
    QCOMPARE(r.statusCode, 200);

    // "network status", in the order sent; hash echoed as sent
    const QStringList want{QStringLiteral("ed2k shared"), QStringLiteral("torrent downloaded"),
                           QStringLiteral("ed3k cancelled"), QStringLiteral("torrent cancelled"),
                           QStringLiteral(" unknown"), QStringLiteral("torrent downloaded"),
                           QStringLiteral("ed3k unknown"), QStringLiteral(" invalid"), QStringLiteral(" invalid")};
    const QJsonArray items = r.json.object().value(QStringLiteral("items")).toArray();
    QCOMPARE(items.size(), sent.size());
    for (qsizetype i = 0; i < items.size(); ++i) {
        const QJsonObject o = items.at(i).toObject();
        QCOMPARE(o.value(QStringLiteral("hash")).toString(), sent.at(i));
        QCOMPARE(o.value(QStringLiteral("network")).toString() + u' ' + o.value(QStringLiteral("status")).toString(),
                 want.at(i));
    }

    QCOMPARE(sendRequest("POST", path, "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", path, "{\"hashes\":[]}").statusCode, 400);
    QCOMPARE(sendRequest("POST", path, "{\"hashes\":[1]}").statusCode, 400);
}

void tst_WebServer::restArchiveExtract()
{
    const QString path = QStringLiteral("/api/v1/archives/torrent/abc/extract");
    const QByteArray body = R"({"names":["dir/a.txt"],"folder":"/tmp"})";
    m_webServer->setArchiveExtractor({});
    QCOMPARE(sendRequest("POST", path, body).statusCode, 503);

    QString kind, id, folder;
    QStringList names;
    int fileIndex = 0;
    int answer = 200;
    m_webServer->setArchiveExtractor([&](const QString& k, const QString& i, int index, const QStringList& n,
                                         const QString& f, const WebServer::ArchiveExtracted& done) {
        kind = k; id = i; fileIndex = index; names = n; folder = f;
        if (answer == 200)
            done(200, {}, {QStringLiteral("dir/a.txt")});
        else
            done(answer, QStringLiteral("No such folder on the core's disk"), {});
    });
    const auto clear = qScopeGuard([this] { m_webServer->setArchiveExtractor({}); });

    Response r = sendRequest("POST", path, body);
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(kind, QStringLiteral("torrent"));
    QCOMPARE(id, QStringLiteral("abc"));
    QCOMPARE(fileIndex, -1);
    QCOMPARE(names, QStringList{QStringLiteral("dir/a.txt")});
    QCOMPARE(folder, QStringLiteral("/tmp"));
    QCOMPARE(r.json.object().value(QStringLiteral("files")).toArray().first().toString(), QStringLiteral("dir/a.txt"));

    answer = 412;
    QCOMPARE(sendRequest("POST", path, body).statusCode, 412);
    // names and folder are required, kind is one of four
    QCOMPARE(sendRequest("POST", path, R"({"folder":"/tmp"})").statusCode, 400);
    QCOMPARE(sendRequest("POST", path, R"({"names":["a"]})").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/archives/zip/abc/extract"), body).statusCode, 400);
}

void tst_WebServer::restBackupConfig()
{
    const QString path = QStringLiteral("/api/v1/app/backup-config");
    QCOMPARE(sendRequest("POST", path, "{}").statusCode, 400);

    // the global prefs save first: a temp config folder, never the user's
    QTemporaryDir config;
    QTemporaryDir dest;
    QVERIFY(config.isValid() && dest.isValid());
    const QString savedConfigDir = thePrefs.configDir();
    thePrefs.setConfigDir(config.path());
    const auto restore = qScopeGuard([&] { thePrefs.setConfigDir(savedConfigDir); });
    {
        QFile f(config.filePath(QStringLiteral("known.met")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("x");
    }

    QCOMPARE(sendRequest("POST", path, R"({"folder":"/no/such/folder/anywhere"})").statusCode, 422);
    const Response r = sendRequest("POST", path,
                                   QJsonDocument(QJsonObject{{QStringLiteral("folder"), dest.path()}}).toJson());
    QCOMPARE(r.statusCode, 200);
    const QString made = r.json.object().value(QStringLiteral("folder")).toString();
    QVERIFY2(made.startsWith(QDir(dest.path()).canonicalPath()) || made.startsWith(dest.path()), qPrintable(made));
    QVERIFY(QFileInfo::exists(QDir(made).filePath(QStringLiteral("known.met"))));
    QVERIFY(r.json.object().value(QStringLiteral("files")).toInt() >= 1);

    // not where others could fetch it
    const QStringList savedShared = thePrefs.sharedDirs();
    const auto restoreShared = qScopeGuard([&] { thePrefs.setSharedDirs(savedShared); });
    thePrefs.setSharedDirs({dest.path()});
    QCOMPARE(sendRequest("POST", path, QJsonDocument(QJsonObject{{QStringLiteral("folder"), dest.path()}}).toJson())
                 .statusCode, 422);
}

void tst_WebServer::restUsenetAbsentWhenRestDisabled()
{
    FakeUsenetBackend fake;
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false, {},
                              [&fake](WebServer& s, WebServerConfig&) { s.setUsenetBackend(&fake); });
    QCOMPARE(rawGetStatus(server->port(), QStringLiteral("/api/v1/usenet"), /*withKey*/ true), 404);
    server->stop();
}

#ifdef EMULE_HAVE_BITTORRENT

void tst_WebServer::restTorrentsListFiltersAndHidesPieceMap()
{
    FakeTorrentBackend fake;
    m_webServer->setTorrentBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setTorrentBackend(nullptr); });

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents"), {}, /*includeAuth*/ false).statusCode, 401);

    Response r = sendRequest("GET", QStringLiteral("/api/v1/torrents"));
    QCOMPARE(r.statusCode, 200);
    QJsonArray rows = r.json.object().value(QStringLiteral("items")).toArray();
    QCOMPARE(rows.size(), 2);
    const QJsonObject a = rows.at(0).toObject();
    QCOMPARE(a.value(QStringLiteral("state")).toString(), QStringLiteral("downloading"));
    QCOMPARE(a.value(QStringLiteral("complete")).toBool(), false);
    QVERIFY(!a.contains(QStringLiteral("pieceMap")));
    QCOMPARE(rows.at(1).toObject().value(QStringLiteral("state")).toString(), QStringLiteral("seeding"));

    const auto idsOf = [this](const QString& filter) {
        QStringList ids;
        const Response f = sendRequest("GET", QStringLiteral("/api/v1/torrents?filter=") + filter);
        for (const QJsonValue& v : f.json.object().value(QStringLiteral("items")).toArray())
            ids << v.toObject().value(QStringLiteral("name")).toString();
        return ids;
    };
    QCOMPARE(idsOf(QStringLiteral("downloading")), QStringList{QStringLiteral("Alpha")});
    QCOMPARE(idsOf(QStringLiteral("seeding")), QStringList{QStringLiteral("Beta")});
    QCOMPARE(idsOf(QStringLiteral("active")), QStringList{QStringLiteral("Alpha")});
    QVERIFY(idsOf(QStringLiteral("paused")).isEmpty());
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents?filter=bogus")).statusCode, 400);

    r = sendRequest("GET", QStringLiteral("/api/v1/torrents?limit=1&offset=1"));
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 2);
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().size(), 1);

    // A literal route an id can never shadow
    r = sendRequest("GET", QStringLiteral("/api/v1/torrents/status"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("running")).toBool());
    QVERIFY(!fake.calls.contains(QStringLiteral("details:status")));

    r = sendRequest("GET", QStringLiteral("/api/v1/capabilities"));
    QVERIFY(r.json.object().value(QStringLiteral("features")).toObject().value(QStringLiteral("torrents")).toBool());
}

void tst_WebServer::restTorrentsGetAndLists()
{
    FakeTorrentBackend fake;
    m_webServer->setTorrentBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setTorrentBackend(nullptr); });
    const QString base = QStringLiteral("/api/v1/torrents/") + FakeTorrentBackend::idA();

    Response r = sendRequest("GET", base);
    QCOMPARE(r.statusCode, 200);
    QJsonObject o = r.json.object();
    QCOMPARE(o.value(QStringLiteral("name")).toString(), QStringLiteral("Alpha"));
    QVERIFY(!o.value(QStringLiteral("pieceMap")).toString().isEmpty());
    QVERIFY(!o.value(QStringLiteral("availabilityMap")).toString().isEmpty());
    const QJsonObject options = o.value(QStringLiteral("options")).toObject();
    QCOMPARE(options.value(QStringLiteral("ratioMode")).toString(), QStringLiteral("global"));
    QCOMPARE(options.value(QStringLiteral("ratio")).toDouble(), 1.0);

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/bt:v1:") + QString(40, QLatin1Char('C'))).statusCode, 404);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/short")).statusCode, 400);

    r = sendRequest("GET", base + QStringLiteral("/files"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().size(), 3);
    r = sendRequest("GET", base + QStringLiteral("/peers"));
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().at(0).toObject()
                 .value(QStringLiteral("flags")).toString(), QStringLiteral("DE"));
    r = sendRequest("GET", base + QStringLiteral("/trackers"));
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().size(), 1);
}

void tst_WebServer::restTorrentsActionsAndRemove()
{
    FakeTorrentBackend fake;
    m_webServer->setTorrentBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setTorrentBackend(nullptr); });
    const QString id = FakeTorrentBackend::idA();
    const QString base = QStringLiteral("/api/v1/torrents/") + id;

    for (const char* action : {"pause", "resume", "recheck", "reannounce"}) {
        const Response r = sendRequest("POST", base + QLatin1Char('/') + QLatin1StringView(action));
        QCOMPARE(r.statusCode, 200);
        QVERIFY(fake.calls.contains(QLatin1StringView(action) + QLatin1Char(':') + id));
    }
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/explode")).statusCode, 400);
    fake.actionResult = false;
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/pause")).statusCode, 409);
    fake.actionResult = true;

    // Destructive: nothing happens without the confirmation
    QCOMPARE(sendRequest("DELETE", base + QStringLiteral("?deleteFiles=true")).statusCode, 400);
    QVERIFY(!fake.calls.contains(QStringLiteral("remove:%1:true").arg(id)));
    QCOMPARE(sendRequest("DELETE", base + QStringLiteral("?deleteFiles=true&confirm=true")).statusCode, 200);
    QVERIFY(fake.calls.contains(QStringLiteral("remove:%1:true").arg(id)));
}

void tst_WebServer::restTorrentsDefaultTrackers()
{
    // #302: no engine needed, a preference; the literal route wins over /torrents/{id}
    const QString path = QStringLiteral("/api/v1/torrents/default-trackers");
    const QString a = QStringLiteral("udp://a.example:6969/announce");
    const QString b = QStringLiteral("https://b.example/announce");
    const auto items = [](const Response& r) {
        QStringList out;
        for (const QJsonValue& v : r.json.object().value(QStringLiteral("items")).toArray())
            out << v.toString();
        return out;
    };
    m_preferences->setBtDefaultTrackers({});
    const auto reset = qScopeGuard([this] { m_preferences->setBtDefaultTrackers({}); });

    QCOMPARE(sendRequest("GET", path, {}, /*includeAuth*/ false).statusCode, 401);
    Response r = sendRequest("GET", path);
    QCOMPARE(r.statusCode, 200);
    QVERIFY(items(r).isEmpty());

    r = sendRequest("PUT", path, QStringLiteral("{\"trackers\":[\"%1\",\"%2\",\"%1\"]}").arg(a, b).toUtf8());
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(items(r), (QStringList{a, b}));
    QCOMPARE(m_preferences->btDefaultTrackers(), (QStringList{a, b}));

    // one bad URL: 400, the list unchanged
    QCOMPARE(sendRequest("PUT", path, QStringLiteral("{\"trackers\":[\"%1\",\"ftp://x/a\"]}").arg(a).toUtf8())
                 .statusCode, 400);
    QCOMPARE(sendRequest("PATCH", path, QByteArrayLiteral("{\"add\":[\"no url\"]}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", path, QByteArrayLiteral("{}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/preferences"),
                         QByteArrayLiteral("{\"btDefaultTrackers\":\"udp://ok.example:1/a mailto:x\"}")).statusCode, 400);
    QCOMPARE(m_preferences->btDefaultTrackers(), (QStringList{a, b}));

    const QString c = QStringLiteral("http://c.example/announce");
    r = sendRequest("PATCH", path, QStringLiteral("{\"add\":[\"%1\",\"%2\"],\"remove\":[\"%3\"]}").arg(c, b, a).toUtf8());
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(items(r), (QStringList{b, c}));

    r = sendRequest("DELETE", path);
    QCOMPARE(r.statusCode, 200);
    QVERIFY(items(r).isEmpty());
    QVERIFY(m_preferences->btDefaultTrackers().isEmpty());
}

void tst_WebServer::restTorrentsEditOptionsFilesTrackers()
{
    FakeTorrentBackend fake;
    m_webServer->setTorrentBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setTorrentBackend(nullptr); });
    const QString base = QStringLiteral("/api/v1/torrents/") + FakeTorrentBackend::idA();

    // Only the fields sent change
    Response r = sendRequest("PATCH", base,
                             QByteArrayLiteral("{\"uploadLimitKb\":50,\"ratioMode\":\"custom\",\"ratio\":2.5}"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(fake.optionMap.value(QStringLiteral("uploadLimitKb")).toInteger(), 50);
    QCOMPARE(fake.optionMap.value(QStringLiteral("ratioMode")).toInteger(), 2);
    QCOMPARE(fake.optionMap.value(QStringLiteral("ratioPercent")).toInteger(), 250);
    QCOMPARE(fake.optionMap.value(QStringLiteral("seedTimeMinutes")).toInteger(), 60);
    QCOMPARE(r.json.object().value(QStringLiteral("ratioMode")).toString(), QStringLiteral("custom"));
    QCOMPARE(sendRequest("PATCH", base, QByteArrayLiteral("{}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", base, QByteArrayLiteral("{\"ratioMode\":\"sometimes\"}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", base, QByteArrayLiteral("{\"uploadLimitKb\":-1}")).statusCode, 400);

    r = sendRequest("PATCH", base + QStringLiteral("/files"),
                    QByteArrayLiteral("{\"files\":[0,2],\"priority\":0}"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(fake.priorities, (QList<int>{0, 4, 0}));
    QCOMPARE(sendRequest("PATCH", base + QStringLiteral("/files"),
                         QByteArrayLiteral("{\"files\":[3],\"priority\":4}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", base + QStringLiteral("/files"),
                         QByteArrayLiteral("{\"files\":[0],\"priority\":9}")).statusCode, 400);
    QCOMPARE(fake.priorities, (QList<int>{0, 4, 0}));

    r = sendRequest("PATCH", base + QStringLiteral("/trackers"),
                    QByteArrayLiteral("{\"add\":[\"https://t2.test/announce\"],"
                                      "\"remove\":[\"udp://tracker.test:6969/announce\"]}"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(fake.trackerUrls, QStringList{QStringLiteral("https://t2.test/announce")});
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().size(), 1);
    QCOMPARE(sendRequest("PATCH", base + QStringLiteral("/trackers"),
                         QByteArrayLiteral("{\"add\":[\"file:///etc/passwd\"]}")).statusCode, 400);
    QCOMPARE(sendRequest("PATCH", base + QStringLiteral("/trackers"), QByteArrayLiteral("{}")).statusCode, 400);
}

void tst_WebServer::restTorrentsAdd()
{
    FakeTorrentBackend fake;
    m_webServer->setTorrentBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setTorrentBackend(nullptr); });

    fake.nextAdd = {TorrentWebAddOutcome::Added, FakeTorrentBackend::idA(), {}};
    Response r = sendRequest("POST", QStringLiteral("/api/v1/torrents"),
                             QByteArrayLiteral("{\"magnet\":\"magnet:?xt=urn:btih:AAAA\",\"paused\":true}"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toString(), FakeTorrentBackend::idA());
    QCOMPARE(r.json.object().value(QStringLiteral("outcome")).toString(), QStringLiteral("added"));
    QCOMPARE(fake.lastMagnet, QStringLiteral("magnet:?xt=urn:btih:AAAA"));
    QVERIFY(fake.lastPaused);

    // an unknown category adds nothing, whichever way it comes
    fake.lastMagnet.clear();
    for (const char* bad : {"4000", "-1", "\"x\""})
        QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/torrents"),
                             QByteArrayLiteral("{\"magnet\":\"magnet:?xt=urn:btih:AAAA\",\"category\":") + bad + '}').statusCode, 400);
    QVERIFY(fake.lastMagnet.isEmpty());
    r = sendRaw(m_port, QByteArrayLiteral("POST"), QStringLiteral("/api/v1/torrents?category=4000"),
                QByteArrayLiteral("d4:infod...ee"), QByteArrayLiteral("application/x-bittorrent"),
                {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 400);

    // The .torrent itself as the body, options in the query
    fake.nextAdd.outcome = TorrentWebAddOutcome::Duplicate;
    r = sendRaw(m_port, QByteArrayLiteral("POST"), QStringLiteral("/api/v1/torrents?paused=false"),
                QByteArrayLiteral("d4:infod...ee"), QByteArrayLiteral("application/x-bittorrent"),
                {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 409);
    QCOMPARE(fake.lastFile, QByteArrayLiteral("d4:infod...ee"));
    QVERIFY(!fake.lastPaused);

    fake.nextAdd.outcome = TorrentWebAddOutcome::Invalid;
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/torrents"),
                         QByteArrayLiteral("{\"magnet\":\"magnet:?bad\"}")).statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/torrents"),
                         QByteArrayLiteral("{\"magnet\":\"http://x.test/a\"}")).statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/torrents"), {}, /*includeAuth*/ false).statusCode, 401);
}

void tst_WebServer::restTorrentsOffOrWithoutBackend()
{
    const QString base = QStringLiteral("/api/v1/torrents/") + FakeTorrentBackend::idA();
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents")).statusCode, 503);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/status")).statusCode, 503);
    QCOMPARE(sendRequest("POST", base + QStringLiteral("/pause")).statusCode, 503);

    // Switched off in the preferences: an empty list, every other route 503
    FakeTorrentBackend fake;
    fake.isRunning = false;
    m_webServer->setTorrentBackend(&fake);
    const auto reset = qScopeGuard([this] { m_webServer->setTorrentBackend(nullptr); });
    Response r = sendRequest("GET", QStringLiteral("/api/v1/torrents"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 0);
    QCOMPARE(sendRequest("GET", base).statusCode, 503);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/torrents"),
                         QByteArrayLiteral("{\"magnet\":\"magnet:?xt=urn:btih:AAAA\"}")).statusCode, 503);
    QVERIFY(!sendRequest("GET", QStringLiteral("/api/v1/torrents/status"))
                 .json.object().value(QStringLiteral("running")).toBool());
}

#else

void tst_WebServer::restTorrentsAbsentWithoutBitTorrent()
{
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents")).statusCode, 404);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/torrents/status")).statusCode, 404);
    const Response r = sendRequest("GET", QStringLiteral("/api/v1/capabilities"));
    QVERIFY(!r.json.object().value(QStringLiteral("features")).toObject().contains(QStringLiteral("torrents")));
    for (const QJsonValue& v : r.json.object().value(QStringLiteral("operations")).toArray())
        QVERIFY2(!v.toString().startsWith(QLatin1StringView("torrents.")), qPrintable(v.toString()));
}

#endif

void tst_WebServer::theUsenetTemplateHasItsSections()
{
    QFile tmpl(eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"));
    QVERIFY(tmpl.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(tmpl.readAll());

    for (const QString& name : {QStringLiteral("USENET"), QStringLiteral("USENET_LIST"),
                                QStringLiteral("USENET_LINE"), QStringLiteral("USENET_FILE_LINE"),
                                QStringLiteral("USENET_DETAILS"), QStringLiteral("USENET_DETAILS_FILE_LINE"),
                                QStringLiteral("USENET_DETAILS_GONE"), QStringLiteral("USENET_UNAVAILABLE")}) {
        QVERIFY2(!templateSection(text, name).isEmpty(), qPrintable(name));
    }

    // The markers the page script reloads on when missing.
    QVERIFY(templateSection(text, QStringLiteral("USENET_LIST")).contains(QStringLiteral("<!--usenet-list-->")));
    QVERIFY(templateSection(text, QStringLiteral("USENET_DETAILS")).contains(QStringLiteral("usenet-details")));
    QVERIFY(templateSection(text, QStringLiteral("USENET_DETAILS_GONE")).contains(QStringLiteral("usenet-details")));

    const QString line = templateSection(text, QStringLiteral("USENET_LINE"));
    for (const QString& key : {QStringLiteral("[UsenetId]"), QStringLiteral("[UsenetName]"),
                               QStringLiteral("[UsenetFiles]"), QStringLiteral("[UsenetFileCount]"),
                               QStringLiteral("icon-[UsenetStatusIcon]")}) {
        QVERIFY2(line.contains(key), qPrintable(key));
    }
    QVERIFY(templateSection(text, QStringLiteral("HEADER")).contains(QStringLiteral("[Page_usenet]")));
    QVERIFY(templateSection(text, QStringLiteral("FOOTER")).contains(QStringLiteral("id=\"usenetmenu\"")));
}

void tst_WebServer::templateEngineSubstitutesInOnePass()
{
    const QHash<QString, QString> vars{
        {QStringLiteral("A"), QStringLiteral("[B] {{Transfer}}")},
        {QStringLiteral("B"), QStringLiteral("bee")},
    };
    // A value is never scanned again, whatever it holds.
    QCOMPARE(WebTemplateEngine::substitute(QStringLiteral("[A]|[B]"), vars),
             QStringLiteral("[B] {{Transfer}}|bee"));

    // Unknown keys, CSS selectors and script subscripts stay as written.
    const QString css = QStringLiteral("input[type=\"text\"], [hidden], a[i], [Nope]");
    QCOMPARE(WebTemplateEngine::substitute(css, vars), css);

    // Without a translator a marker is its own text, escaped for where it stands.
    QCOMPARE(WebTemplateEngine::substitute(QStringLiteral("<b>{{A & B}}</b>'{{js:It's}}'")),
             QStringLiteral("<b>A &amp; B</b>'It\\x27s'"));
}

void tst_WebServer::templateMarkersEscapeHostileTranslations()
{
    TranslationRouter router{QStringList{}};
    router.setTranslator(QStringLiteral("xx"), std::make_unique<HostileTranslator>());
    QCoreApplication::installTranslator(&router);
    const auto uninstall = qScopeGuard([&router] { QCoreApplication::removeTranslator(&router); });

    const QHash<QString, QString> vars{{QStringLiteral("Session"), QStringLiteral("SECRET")}};
    const QString tmpl = QStringLiteral(
        "<a title=\"{{Tip}}\">{{Tip}}</a><script>x='{{js:Tip}}';</script>[Session]");

    // Outside a scope the router translates nothing.
    QCOMPARE(WebTemplateEngine::substitute(tmpl, vars),
             QStringLiteral("<a title=\"Tip\">Tip</a><script>x='Tip';</script>SECRET"));

    const TranslationRouter::Scope scope(&router, QStringLiteral("xx"));
    const QString out = WebTemplateEngine::substitute(tmpl, vars);
    QVERIFY2(out.contains(QStringLiteral(
                 "<a title=\"&lt;i&gt;&quot;&#39;[Session]{{Transfer}}&amp;&lt;/i&gt;Tip\">")),
             qPrintable(out));
    QVERIFY2(out.contains(QStringLiteral(
                 "x='\\x3ci\\x3e\\x22\\x27[Session]{{Transfer}}\\x26\\x3c/i\\x3eTip';")),
             qPrintable(out));
    // The translation's "[Session]" is text: only the template's own key was filled.
    QCOMPARE(out.count(QStringLiteral("SECRET")), 1);
}

void tst_WebServer::templateMarkersMatchTheStringsHeader()
{
    QFile tmpl(eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"));
    QVERIFY(tmpl.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(tmpl.readAll());

    const QStringList markers = WebTemplateEngine::markerTexts(text);
    QVERIFY(markers.size() > 100);
    const QSet<QString> inTemplate(markers.cbegin(), markers.cend());

    QSet<QString> inHeader;
    for (const char* source : kWebTemplateStrings)
        inHeader.insert(QString::fromUtf8(source));
    // Stale means lupdate misses strings: run scripts/extract_web_strings.py.
    QVERIFY2(inHeader == inTemplate, "WebTemplateStrings.h is stale");

    // Plain text only: an entity or a tag would reach translators as markup.
    for (const QString& m : markers)
        QVERIFY2(!m.contains(QLatin1Char('<')) && !m.contains(QLatin1Char('&')), qPrintable(m));

    // Every "{{" in the template opens a marker the engine recognises.
    QCOMPARE(text.count(QStringLiteral("{{")), markers.size());
}

void tst_WebServer::pagesEscapeHostileServerLogAndShareText()
{
    const QString hostile = QStringLiteral("<x>\"'[Session]");

    // Public either way round: addServer() refuses loopback and LAN addresses.
    auto owned = std::make_unique<Server>(0x5E0B0C5Du, uint16(4242));
    owned->setName(hostile);
    owned->setDescription(hostile);
    Server* srv = m_serverList->addServer(std::move(owned));
    QVERIFY(srv);
    const auto dropServer = qScopeGuard([this, srv] { m_serverList->removeServer(srv); });

    const QString savedNick = m_preferences->nick();
    m_preferences->setNick(hostile);
    const auto restoreNick = qScopeGuard([this, savedNick] { m_preferences->setNick(savedNick); });

    auto* known = new KnownFile();
    uint8 hash[16];
    std::memset(hash, 0x3C, 16);
    known->setFileHash(hash);
    known->setFileName(hostile + QStringLiteral(".avi"));
    known->setFileSize(1234);
    m_knownFiles->safeAddKFile(known);
    QVERIFY(m_sharedFiles->safeAddKFile(known));
    const auto dropShare = qScopeGuard([this, known] { m_sharedFiles->removeFile(known); });

    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ false,
                              eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [hostile](WebServer& s, WebServerConfig& config) {
        s.setLogProvider([hostile](bool) { return QStringLiteral("12:00:00 ") + hostile + QLatin1Char('\n'); });
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString ses = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!ses.isEmpty());

    for (const QString& page : {QStringLiteral("server"), QStringLiteral("log"),
                                QStringLiteral("debuglog"), QStringLiteral("options"),
                                QStringLiteral("myinfo")}) {
        const QString html = rawGetBody(port, QStringLiteral("/?ses=%1&w=%2").arg(ses, page));
        QVERIFY2(!html.contains(QStringLiteral("<x>")), qPrintable(page));
        // Escaped, with "[Session]" left as the text it is.
        QVERIFY2(html.contains(QStringLiteral("&lt;x&gt;&quot;&#39;[Session]")), qPrintable(page));
    }

    // Remote-controlled values reach the menu scripts through data attributes only.
    const QString servers = rawGetBody(port, QStringLiteral("/?ses=%1&w=server").arg(ses));
    QVERIFY(servers.contains(QStringLiteral("servermenu(event,this.dataset.ip,this.dataset.port)")));
    const QString shared = rawGetBody(port, QStringLiteral("/?ses=%1&w=shared").arg(ses));
    // A share keeps only what a file name may hold; whatever survived, escaped.
    QVERIFY(!shared.contains(QStringLiteral("<x>")));
    QVERIFY2(shared.contains(WebTemplateEngine::htmlEscape(known->fileName())),
             qPrintable(known->fileName()));
    QVERIFY(shared.contains(QStringLiteral("data-link=\"ed2k://|file|")));
    QVERIFY(shared.contains(QStringLiteral("sharedmenu(event,this.dataset.link,this.dataset.hash)")));
    // Preview menu item needs a stream token on the page
    QVERIFY(shared.contains(QStringLiteral("data-hash=\"") + md4str(known->fileHash()) + QLatin1Char('"')));
    QVERIFY(shared.contains(QRegularExpression(QStringLiteral("STREAM_TOKEN='[0-9a-f]{16,}'"))));

    server->stop();
}

void tst_WebServer::languageOverrideIsPerSession()
{
    TranslationRouter router{QStringList{}};
    router.setTranslator(QStringLiteral("xx"), std::make_unique<PrefixTranslator>());
    QCoreApplication::installTranslator(&router);
    const auto uninstall = qScopeGuard([&router] { QCoreApplication::removeTranslator(&router); });

    const QString savedLanguage = m_preferences->language();
    m_preferences->setLanguage(QStringLiteral("en_US"));
    const auto restoreLanguage =
        qScopeGuard([this, savedLanguage] { m_preferences->setLanguage(savedLanguage); });

    FakeUsenetBackend fake;
    auto server = startServer(/*webUiEnabled*/ true, /*restApiEnabled*/ true,
                              eMule::testing::projectDataDir() + QStringLiteral("/config/eMule.tmpl"),
                              [&router, &fake](WebServer& s, WebServerConfig& config) {
        s.setTranslationRouter(&router);
        s.setUsenetBackend(&fake);
        config.adminPasswordHash = sha256Hex(QStringLiteral("admin-pw"));
    });
    const uint16 port = server->port();
    const QString one = webLogin(port, QStringLiteral("admin-pw"));
    const QString two = webLogin(port, QStringLiteral("admin-pw"));
    QVERIFY(!one.isEmpty() && !two.isEmpty() && one != two);

    // The menu offers the language; the app's own is English, so nothing is translated.
    QString page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer").arg(one));
    QVERIFY(page.contains(QStringLiteral("<option value=\"xx\">")));
    QVERIFY(page.contains(QStringLiteral("<br>Transfer</a>")));

    // A code nothing is installed for changes nothing.
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&setlang=zz_ZZ").arg(one));
    QVERIFY(page.contains(QStringLiteral("<br>Transfer</a>")));

    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&setlang=xx").arg(one));
    QVERIFY2(page.contains(QStringLiteral("<br>XX:Transfer</a>")), qPrintable(page.left(6000)));
    QVERIFY(page.contains(QStringLiteral("<html lang=\"xx\">")));
    QVERIFY(page.contains(QStringLiteral("<option value=\"xx\" selected>")));

    // It sticks to the session, C++ strings included...
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(one));
    QVERIFY(page.contains(QStringLiteral("XX:2 download(s), 1 active")));
    QVERIFY(page.contains(QStringLiteral("lang:'xx'")));

    // ...and to that session only.
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=usenet").arg(two));
    QVERIFY(page.contains(QStringLiteral(">2 download(s), 1 active")));
    QVERIFY(!page.contains(QStringLiteral("XX:")));

    // The page's JSON speaks the session's language; the REST API stays English.
    Response r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/usenet/action?ses=%1").arg(one),
                         QByteArrayLiteral("op=pause&id=nope"),
                         QByteArrayLiteral("application/x-www-form-urlencoded"));
    QCOMPARE(r.statusCode, 404);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject()
                 .value(QStringLiteral("message")).toString(),
             QStringLiteral("XX:Usenet item not found"));
    r = sendRaw(port, QByteArrayLiteral("POST"), QStringLiteral("/api/v1/usenet/nope/pause"), {}, {},
                {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 404);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject()
                 .value(QStringLiteral("message")).toString(),
             QStringLiteral("Usenet item not found"));

    // Empty follows the app again.
    page = rawGetBody(port, QStringLiteral("/?ses=%1&w=transfer&setlang=").arg(one));
    QVERIFY(page.contains(QStringLiteral("<br>Transfer</a>")));

    server->stop();
}

void tst_WebServer::shippedGermanTranslatesTheWebContext()
{
    // The German catalogue the build compiles, found the way the daemon finds it.
    // Asserted, not skipped: a missing .qm is exactly what goes unnoticed otherwise.
    // Only a packaging config (EMULE_SEED_FROM_SOURCE_TREE=OFF) has no way to find it.
    if (QStringLiteral(EMULE_DEV_LANG_DIR).isEmpty()
        && !QDir(QCoreApplication::applicationDirPath() + QStringLiteral("/lang")).exists())
        QSKIP("EMULE_SEED_FROM_SOURCE_TREE=OFF: no build-tree catalogue");
    TranslationRouter router(AppConfig::langCandidates(QCoreApplication::applicationDirPath()));
    const QList<AppLanguage> languages = router.availableLanguages();
    QVERIFY2(std::ranges::any_of(languages,
                                 [](const AppLanguage& l) { return l.code == QLatin1String("de_DE"); }),
             "no emuleqt_de_DE.qm found -- build the emuleqt target first");
    QCoreApplication::installTranslator(&router);
    const auto uninstall = qScopeGuard([&router] { QCoreApplication::removeTranslator(&router); });

    const TranslationRouter::Scope scope(&router, QStringLiteral("de_DE"));
    // A template marker and a page builder's own string.
    const QString marker = WebTemplateEngine::substitute(QStringLiteral("{{Back to the queue}}"));
    QVERIFY2(marker != QStringLiteral("Back to the queue"), qPrintable(marker));
    const QString builder = WebServer::tr("Usenet engine unavailable");
    QVERIFY2(builder != QStringLiteral("Usenet engine unavailable"), qPrintable(builder));
}

QTEST_MAIN(tst_WebServer)
// ---------------------------------------------------------------------------
// Operation table
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] QString headerValue(const QMap<QString, QString>& headers, const char* name)
{
    for (auto it = headers.begin(); it != headers.end(); ++it) {
        if (it.key().compare(QLatin1StringView(name), Qt::CaseInsensitive) == 0)
            return it.value();
    }
    return {};
}

[[nodiscard]] QByteArray json(const QJsonObject& o)
{
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

/// Every "$ref" below @p value.
void collectRefs(const QJsonValue& value, QStringList& refs)
{
    if (value.isArray()) {
        for (const QJsonValue& v : value.toArray())
            collectRefs(v, refs);
    } else if (value.isObject()) {
        const QJsonObject o = value.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            if (it.key() == QLatin1StringView("$ref"))
                refs.append(it.value().toString());
            else
                collectRefs(it.value(), refs);
        }
    }
}

} // namespace

void tst_WebServer::api_healthNeedsNoKeyAndRepliesCarryTheContractVersion()
{
    Response r = sendRequest("GET", QStringLiteral("/api/v1/health"), {}, /*includeAuth*/ false);
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("status")).toString(), QStringLiteral("ok"));
    QCOMPARE(r.json.object().size(), 1);   // nothing else leaks without a key

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/app"), {}, false).statusCode, 401);
    r = sendRequest("GET", QStringLiteral("/api/v1/app"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("version")).toString(), QString(kAppVersion));
    QCOMPARE(headerValue(r.headers, "X-Contract-Version"), QString::number(api::kContractVersion));

    // The Bearer form is the same key.
    r = sendRaw(m_port, "GET", QStringLiteral("/api/v1/app"), {}, {},
                {{QByteArrayLiteral("Authorization"), "Bearer " + m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 200);
}

void tst_WebServer::api_unknownRouteIsAJsonError()
{
    const Response r = sendRequest("GET", QStringLiteral("/api/v1/no-such-thing"));
    QCOMPARE(r.statusCode, 404);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject()
                 .value(QStringLiteral("code")).toInt(), 404);
}

void tst_WebServer::api_validationRejectsWhatTheTableDoesNotDeclare()
{
    const auto get = [this](const char* path) {
        return sendRequest("GET", QString::fromLatin1(path)).statusCode;
    };
    QCOMPARE(get("/api/v1/downloads?limit=5&offset=0"), 200);
    QCOMPARE(get("/api/v1/downloads?colour=red"), 400);      // unknown parameter
    QCOMPARE(get("/api/v1/downloads?limit=0"), 400);
    QCOMPARE(get("/api/v1/downloads?limit=1001"), 400);
    QCOMPARE(get("/api/v1/downloads?limit=many"), 400);
    QCOMPARE(get("/api/v1/downloads?offset=-1"), 400);
    QCOMPARE(get("/api/v1/stats?limit=5"), 400);             // not a list
    QCOMPARE(get("/api/v1/logs?level=loud"), 400);           // enum
    QCOMPARE(get("/api/v1/search/abc/results"), 400);        // typed path

    const auto post = [this](const char* path, const char* body) {
        return sendRequest("POST", QString::fromLatin1(path), QByteArray(body));
    };
    QCOMPARE(post("/api/v1/search", "{\"expression\":\"x\",\"colour\":\"red\"}").statusCode, 400);
    QCOMPARE(post("/api/v1/search", "{\"expression\":\"x\",\"type\":\"bogus\"}").statusCode, 400);
    QCOMPARE(post("/api/v1/search", "{\"type\":\"kad\"}").statusCode, 400);          // missing
    QCOMPARE(post("/api/v1/search", "{\"expression\":7}").statusCode, 400);        // type
    QCOMPARE(post("/api/v1/search", "not json").statusCode, 400);
    QCOMPARE(post("/api/v1/servers", "{\"address\":\"80.1.2.7\",\"port\":70000}").statusCode, 400);
    // A route that takes no body takes no fields either.
    QCOMPARE(post("/api/v1/kad/stop", "{\"x\":1}").statusCode, 400);

    // The message names the field, so a caller can fix it.
    const Response r = post("/api/v1/search", "{\"expression\":\"x\",\"colour\":\"red\"}");
    QVERIFY(r.json.object().value(QStringLiteral("error")).toObject()
                .value(QStringLiteral("message")).toString().contains(QStringLiteral("colour")));
}

void tst_WebServer::api_destructiveCallsNeedConfirm()
{
    const QString hash = QStringLiteral("00112233445566778899AABBCCDDEEFF");
    const QString path = QStringLiteral("/api/v1/downloads/%1/cancel").arg(hash);
    QCOMPARE(sendRequest("POST", path).statusCode, 400);
    QCOMPARE(sendRequest("POST", path, QByteArrayLiteral("{\"confirm\":false}")).statusCode, 400);
    // Confirmed: now it gets as far as looking for the download.
    QCOMPARE(sendRequest("POST", path, QByteArrayLiteral("{\"confirm\":true}")).statusCode, 404);

    QVERIFY(!m_apiBackend.shutdownRequested);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/app/shutdown")).statusCode, 400);
    QVERIFY(!m_apiBackend.shutdownRequested);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/app/shutdown"),
                         QByteArrayLiteral("{\"confirm\":true}")).statusCode, 200);
    QVERIFY(m_apiBackend.shutdownRequested);
    m_apiBackend.shutdownRequested = false;

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/app/restart")).statusCode, 400);
    QVERIFY(!m_apiBackend.restartRequested);
    const Response restart = sendRequest("POST", QStringLiteral("/api/v1/app/restart"),
                                         QByteArrayLiteral("{\"confirm\":true}"));
    QCOMPARE(restart.statusCode, 200);
    QVERIFY(m_apiBackend.restartRequested);
    QVERIFY(!m_apiBackend.shutdownRequested);
    m_apiBackend.restartRequested = false;
}

void tst_WebServer::api_downloadsAddEditAndClear()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QStringList savedTemp = thePrefs.tempDirs();
    const auto restore = qScopeGuard([&] {
        m_downloadQueue->deleteAll();
        thePrefs.setTempDirs(savedTemp);
    });
    thePrefs.setTempDirs({temp.path()});
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    const uint8 md4[16] = {0x61, 9, 8, 7, 6, 5, 4, 3, 2, 1, 10, 11, 12, 13, 14, 15};
    const QString hash = md4str(md4);
    const QString link = QStringLiteral("ed2k://|file|rest.bin|20000000|%1|/").arg(hash);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/downloads"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/downloads"),
                         json({{QStringLiteral("link"), QStringLiteral("http://x.test/a")}})).statusCode, 400);
    QCOMPARE(m_downloadQueue->fileCount(), 0);

    Response r = sendRequest("POST", QStringLiteral("/api/v1/downloads"),
                             json({{QStringLiteral("link"), link}, {QStringLiteral("paused"), true}}));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("added")).toInt(), 1);
    QCOMPARE(m_downloadQueue->fileCount(), 1);

    // Again: not an error, and said so.
    r = sendRequest("POST", QStringLiteral("/api/v1/downloads"), json({{QStringLiteral("link"), link}}));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("added")).toInt(), 0);
    QVERIFY(r.json.object().value(QStringLiteral("items")).toArray().at(0).toObject()
                .value(QStringLiteral("alreadyQueued")).toBool());

    r = sendRequest("GET", QStringLiteral("/api/v1/downloads"));
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 1);
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().at(0).toObject()
                 .value(QStringLiteral("fileName")).toString(), QStringLiteral("rest.bin"));

    const QString item = QStringLiteral("/api/v1/downloads/") + hash;
    r = sendRequest("PATCH", item, "{\"name\":\"renamed.bin\",\"priority\":\"high\"}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("fileName")).toString(), QStringLiteral("renamed.bin"));
    QCOMPARE(r.json.object().value(QStringLiteral("downPriority")).toString(), QStringLiteral("high"));
    QCOMPARE(r.json.object().value(QStringLiteral("isAutoDownPriority")).toBool(), false);

    // One bad field: nothing of the request is applied.
    QCOMPARE(sendRequest("PATCH", item, "{\"name\":\"again.bin\",\"category\":99}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{\"name\":\"a|b\"}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{\"priority\":\"urgent\"}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", item, "{}").statusCode, 400);
    QCOMPARE(sendRequest("GET", item).json.object().value(QStringLiteral("fileName")).toString(),
             QStringLiteral("renamed.bin"));

    QCOMPARE(sendRequest("POST", item + QStringLiteral("/resume")).statusCode, 200);
    r = sendRequest("POST", item + QStringLiteral("/pause"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("isPaused")).toBool());
    QCOMPARE(sendRequest("POST", item + QStringLiteral("/stop")).statusCode, 200);
    r = sendRequest("GET", item + QStringLiteral("/sources"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 0);

    // Nothing is complete, so nothing is cleared.
    r = sendRequest("POST", QStringLiteral("/api/v1/downloads/clear-completed"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("removed")).toInt(), 0);

    QCOMPARE(sendRequest("POST", item + QStringLiteral("/cancel"), "{\"confirm\":true}").statusCode, 200);
    QCOMPARE(m_downloadQueue->fileCount(), 0);
    QCOMPARE(sendRequest("GET", item).statusCode, 404);
}

void tst_WebServer::api_serversLifecycle()
{
    const auto count = [this] {
        return sendRequest("GET", QStringLiteral("/api/v1/servers")).json.object()
            .value(QStringLiteral("total")).toInt();
    };
    const int before = count();
    const QByteArray body = "{\"address\":\"80.1.2.77\",\"port\":4661,\"name\":\"Table test\"}";

    Response r = sendRequest("POST", QStringLiteral("/api/v1/servers"), body);
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("added")).toBool());
    QCOMPARE(count(), before + 1);

    r = sendRequest("POST", QStringLiteral("/api/v1/servers"), body);
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("alreadyListed")).toBool());
    QCOMPARE(count(), before + 1);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/servers/80.1.2.99/4661/connect")).statusCode, 404);
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/servers/80.1.2.77/0")).statusCode, 400);
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/servers/80.1.2.77/4661")).statusCode, 200);
    QCOMPARE(count(), before);
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/servers/80.1.2.77/4661")).statusCode, 404);

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/servers/import"),
                         "{\"url\":\"ftp://x.test/server.met\"}").statusCode, 400);
}

void tst_WebServer::api_categoriesThroughTheBackend()
{
    const QJsonArray saved = m_apiBackend.categoryRows;
    const auto restore = qScopeGuard([&] { m_apiBackend.categoryRows = saved; });
    m_apiBackend.calls.clear();

    Response r = sendRequest("POST", QStringLiteral("/api/v1/categories"), "{\"title\":\"Films\"}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("items")).toArray().size(), 2);
    // The default entry is carried by its old index, the new one has none.
    QVERIFY(m_apiBackend.calls.contains(QStringLiteral("cat:0<-0")));
    QVERIFY(m_apiBackend.calls.contains(QStringLiteral("cat:1<--1")));

    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/categories"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("POST", QStringLiteral("/api/v1/categories"), "{\"title\":\"B\"}").statusCode, 200);

    r = sendRequest("PATCH", QStringLiteral("/api/v1/categories/1"), "{\"comment\":\"hd\"}");
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(m_apiBackend.categoryRows.at(1).toObject().value(QStringLiteral("comment")).toString(),
             QStringLiteral("hd"));
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/categories/1"), "{}").statusCode, 400);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/categories/9"), "{\"comment\":\"x\"}").statusCode, 404);
    QCOMPARE(sendRequest("PATCH", QStringLiteral("/api/v1/categories/0"), "{\"comment\":\"x\"}").statusCode, 400);

    // Removing the first of two: the second moves down and says where it came from.
    m_apiBackend.calls.clear();
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/categories/1")).statusCode, 400);
    QCOMPARE(sendRequest("DELETE", QStringLiteral("/api/v1/categories/1?confirm=true")).statusCode, 200);
    QVERIFY(m_apiBackend.calls.contains(QStringLiteral("cat:1<-2")));
    QCOMPARE(m_apiBackend.categoryRows.at(1).toObject().value(QStringLiteral("title")).toString(),
             QStringLiteral("B"));

    r = sendRequest("GET", QStringLiteral("/api/v1/categories"));
    QCOMPARE(r.json.object().value(QStringLiteral("total")).toInt(), 2);
}

void tst_WebServer::api_preferenceSchemaHoldsNoSecrets()
{
    const Response r = sendRequest("GET", QStringLiteral("/api/v1/preferences/schema"));
    QCOMPARE(r.statusCode, 200);
    const QJsonArray rows = r.json.object().value(QStringLiteral("items")).toArray();
    QVERIFY(rows.size() > 40);

    const QCborMap all = m_preferences->toIpcMap();
    const QJsonObject values = sendRequest("GET", QStringLiteral("/api/v1/preferences")).json.object();
    QCOMPARE(values.size(), rows.size());

    static const QRegularExpression secret(
        QStringLiteral("password|apikey|token|license|accountid|unpacker|certpath|keypath|templatepath"),
        QRegularExpression::CaseInsensitiveOption);
    // Not secret: archive password is published with the PACKED record
    static const QStringList publicByDesign{QStringLiteral("ed3kHosterUploadPassword")};
    for (const QJsonValue& v : rows) {
        const QJsonObject row = v.toObject();
        const QString key = row.value(QStringLiteral("key")).toString();
        // Read through the IPC map: a key that is not there has no value to show.
        QVERIFY2(all.contains(key), qPrintable(key));
        QVERIFY2(values.contains(key), qPrintable(key));
        QVERIFY2(publicByDesign.contains(key) || !secret.match(key).hasMatch(), qPrintable(key));
        QVERIFY2(!row.value(QStringLiteral("description")).toString().isEmpty(), qPrintable(key));
        QCOMPARE(values.value(key), all.value(key).toJsonValue());
    }

    // The API cannot switch its own access on or off, or reach a credential.
    const auto patch = [this](const char* body) {
        return sendRequest("PATCH", QStringLiteral("/api/v1/preferences"), QByteArray(body)).statusCode;
    };
    QCOMPARE(patch("{\"webServerMcpEnabled\":true}"), 400);
    QCOMPARE(patch("{\"webServerApiKey\":\"x\"}"), 400);
    QCOMPARE(patch("{\"proxyPassword\":\"x\"}"), 400);
    QCOMPARE(patch("{\"usenetExternalUnpacker\":\"/bin/sh\"}"), 400);
    QCOMPARE(patch("{\"maxSourcesPerFile\":5001}"), 400);
    // programs run by the core and the media server's reach are not set remotely
    QCOMPARE(patch("{\"ed3kHosterUploadArchiverCommand\":\"/bin/sh -c id\"}"), 400);
    QCOMPARE(patch("{\"ed3kHosterUploadArchiver\":1}"), 400);
    QCOMPARE(patch("{\"completionCommand\":\"/bin/sh -c id\"}"), 400);
    QCOMPARE(patch("{\"completionCommandEnabled\":true}"), 400);
    QCOMPARE(patch("{\"completionCommandNetworks\":1}"), 400);
    QCOMPARE(patch("{\"ed3kMediaBind\":\"0.0.0.0\"}"), 400);
    QCOMPARE(patch("{\"ed3kMediaToken\":\"\"}"), 400);
    QVERIFY(!values.contains(QStringLiteral("ed3kMediaToken")));
    // download folders are set remotely on purpose
    const PrefSpec* incoming = findPreferenceSpec(u"incomingDir");
    QVERIFY(incoming);
    QVERIFY(incoming->writable);

    // The same table holds the IPC setter to its ranges.
    const PrefSpec* spec = findPreferenceSpec(u"maxSourcesPerFile");
    QVERIFY(spec);
    QVERIFY(preferenceProblem(*spec, QCborValue(400)).isEmpty());
    QVERIFY(!preferenceProblem(*spec, QCborValue(0)).isEmpty());
    QVERIFY(!preferenceProblem(*spec, QCborValue(QStringLiteral("400"))).isEmpty());
}

void tst_WebServer::api_logsFilterAndResume()
{
    m_apiBackend.records = {
        {1, QStringLiteral("core"), QtDebugMsg, QStringLiteral("d"), 100},
        {2, QStringLiteral("core"), QtInfoMsg, QStringLiteral("i"), 101},
        {3, QStringLiteral("core"), QtWarningMsg, QStringLiteral("w"), 102},
        {4, QStringLiteral("core"), QtCriticalMsg, QStringLiteral("e"), 103},
    };
    const auto reset = qScopeGuard([this] { m_apiBackend.records.clear(); });
    const auto messages = [this](const char* query, qint64* lastId = nullptr) {
        const QJsonObject o = sendRequest("GET", QStringLiteral("/api/v1/logs") + QLatin1StringView(query))
                                  .json.object();
        if (lastId)
            *lastId = o.value(QStringLiteral("lastId")).toInteger();
        QString out;
        for (const QJsonValue& v : o.value(QStringLiteral("items")).toArray())
            out += v.toObject().value(QStringLiteral("message")).toString();
        return out;
    };

    qint64 lastId = 0;
    QCOMPARE(messages("", &lastId), QStringLiteral("diwe"));
    QCOMPARE(lastId, 4);
    QCOMPARE(messages("?level=warning"), QStringLiteral("we"));   // info is below warning
    QCOMPARE(messages("?level=info"), QStringLiteral("iwe"));
    QCOMPARE(messages("?limit=2"), QStringLiteral("we"));         // the newest, oldest first
    QCOMPARE(messages("?since=3"), QStringLiteral("e"));
    QCOMPARE(messages("?since=4", &lastId), QString());
    QCOMPARE(lastId, 4);

    const QJsonObject first = sendRequest("GET", QStringLiteral("/api/v1/logs?limit=1&level=error"))
                                  .json.object().value(QStringLiteral("items")).toArray().at(0).toObject();
    QCOMPARE(first.value(QStringLiteral("severity")).toString(), QStringLiteral("error"));
    QCOMPARE(first.value(QStringLiteral("timestamp")).toInteger(), 103);
}

void tst_WebServer::api_overviewRoutesAnswer()
{
    Response r = sendRequest("GET", QStringLiteral("/api/v1/snapshot"));
    QCOMPARE(r.statusCode, 200);
    for (const char* key : {"version", "ed2k", "kad", "downloads", "uploads", "netBlocked"})
        QVERIFY2(r.json.object().contains(QLatin1StringView(key)), key);

    r = sendRequest("GET", QStringLiteral("/api/v1/capabilities"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("features")).toObject()
                .value(QStringLiteral("restApi")).toBool());
    QVERIFY(r.json.object().value(QStringLiteral("operations")).toArray()
                .contains(QStringLiteral("downloads.add")));

    r = sendRequest("GET", QStringLiteral("/api/v1/network"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().contains(QStringLiteral("client")));
    QCOMPARE(r.json.object().value(QStringLiteral("web")).toObject()
                 .value(QStringLiteral("port")).toInt(), int(m_port));

    r = sendRequest("GET", QStringLiteral("/api/v1/kad"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("running")).toBool(), false);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/kad/nodes")).json.object()
                 .value(QStringLiteral("total")).toInt(-1), 0);

    // Answers while Kad is stopped too: the counters outlive a Kad stop.
    r = sendRequest("GET", QStringLiteral("/api/v1/kad/stats"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("current")).toObject()
                 .value(QStringLiteral("running")).toBool(true), false);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/clients/stats")).statusCode, 200);

    for (const char* path : {"/api/v1/uploads", "/api/v1/upload-queue"}) {
        r = sendRequest("GET", QString::fromLatin1(path));
        QCOMPARE(r.statusCode, 200);
        QVERIFY(r.json.object().value(QStringLiteral("items")).isArray());
        QVERIFY(r.json.object().value(QStringLiteral("summary")).toObject()
                    .contains(QStringLiteral("waitingUserCount")));
    }

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/search")).statusCode, 200);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/nat")).statusCode, 200);
    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/diagnostics")).statusCode, 200);
    r = sendRequest("GET", QStringLiteral("/api/v1/shared/directories"));
    QCOMPARE(r.statusCode, 200);
    QVERIFY(r.json.object().value(QStringLiteral("directories")).isArray());
    // A path that is not a directory changes nothing.
    QCOMPARE(sendRaw(m_port, "PUT", QStringLiteral("/api/v1/shared/directories"),
                     "{\"directories\":[\"/no/such/dir/anywhere\"]}", "application/json",
                     {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}}).statusCode, 400);

    // nor the config folder, anything inside it, or a temp folder; a parent is fine
    QTemporaryDir top;
    QVERIFY(QDir(top.path()).mkpath(QStringLiteral("cfg/ed3k")));
    QVERIFY(QDir(top.path()).mkpath(QStringLiteral("tmp")));
    const QString savedConfig = thePrefs.configDir();
    const QStringList savedTemps = thePrefs.tempDirs();
    const QStringList savedShared = thePrefs.sharedDirs();
    const auto restore = qScopeGuard([&] {
        thePrefs.setConfigDir(savedConfig);
        thePrefs.setTempDirs(savedTemps);
        thePrefs.setSharedDirs(savedShared);
    });
    thePrefs.setConfigDir(top.filePath(QStringLiteral("cfg")));
    thePrefs.setTempDirs({top.filePath(QStringLiteral("tmp"))});
    const auto put = [this](const QString& dir) {
        const QByteArray body = QJsonDocument(QJsonObject{{QStringLiteral("directories"), QJsonArray{dir}}}).toJson();
        return sendRaw(m_port, "PUT", QStringLiteral("/api/v1/shared/directories"), body, "application/json",
                       {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}}).statusCode;
    };
    for (const char* dir : {"cfg", "cfg/ed3k", "tmp"})
        QCOMPARE(put(top.filePath(QString::fromLatin1(dir))), 400);
    QCOMPARE(thePrefs.sharedDirs(), savedShared);
    QVERIFY(put(top.path()) != 400);   // 500: no preferences.yml behind this fixture
    QCOMPARE(thePrefs.sharedDirs(), QStringList{QDir::cleanPath(top.path())});
}

void tst_WebServer::api_openApiDescribesEveryRoute()
{
    // Readable without a key: a browser fetches it for the playground.
    const Response r = sendRequest("GET", QStringLiteral("/api/v1/openapi.json"), {}, false);
    QCOMPARE(r.statusCode, 200);
    const QJsonObject doc = r.json.object();
    QCOMPARE(doc.value(QStringLiteral("openapi")).toString(), QStringLiteral("3.1.0"));
    const QJsonObject paths = doc.value(QStringLiteral("paths")).toObject();

    QSet<QString> ids;
    QSet<QString> tools;
    for (const api::Operation& op : m_webServer->api().operations()) {
        QVERIFY2(!ids.contains(op.id), qPrintable(op.id));
        ids.insert(op.id);
        QVERIFY2(!op.summary.isEmpty(), qPrintable(op.id));
        if (!op.mcpTool.isEmpty()) {
            QVERIFY2(!tools.contains(op.mcpTool), qPrintable(op.mcpTool));
            tools.insert(op.mcpTool);
        }

        const QJsonObject entry = paths.value(op.path).toObject()
                                      .value(api::methodName(op.method)).toObject();
        QVERIFY2(!entry.isEmpty(), qPrintable(op.path));
        QCOMPARE(entry.value(QStringLiteral("operationId")).toString(), op.id);

        // Every path placeholder is a declared, required parameter.
        for (const QString& name : api::Registry::pathParamNames(op.path)) {
            bool found = false;
            for (const QJsonValue& p : entry.value(QStringLiteral("parameters")).toArray()) {
                const QJsonObject o = p.toObject();
                found = found || (o.value(QStringLiteral("name")).toString() == name
                                  && o.value(QStringLiteral("in")).toString() == QLatin1StringView("path")
                                  && o.value(QStringLiteral("required")).toBool());
            }
            QVERIFY2(found, qPrintable(op.id + u'/' + name));
        }

        // The tool schema lists the same parameters.
        const QJsonObject properties = api::inputSchema(op).value(QStringLiteral("properties")).toObject();
        QCOMPARE(properties.size(), op.params.size());
    }
    QVERIFY(ids.size() > 60);

    QStringList refs;
    collectRefs(doc, refs);
    QVERIFY(!refs.isEmpty());
    const QJsonObject schemas = doc.value(QStringLiteral("components")).toObject()
                                    .value(QStringLiteral("schemas")).toObject();
    for (const QString& ref : std::as_const(refs)) {
        QVERIFY2(ref.startsWith(QStringLiteral("#/components/schemas/")), qPrintable(ref));
        QVERIFY2(schemas.contains(ref.section(u'/', -1)), qPrintable(ref));
    }

    // The documented rows are the rows: same fields as the serializers write.
    const auto fields = [&schemas](const char* name) {
        QStringList keys = schemas.value(QLatin1StringView(name)).toObject()
                               .value(QStringLiteral("properties")).toObject().keys();
        keys.sort();
        return keys;
    };
    PartFile partFile;
    QStringList actual = toJson(partFile).keys();
    actual.sort();
    QCOMPARE(fields("Download"), actual);
    QCOMPARE(toJson(partFile).value(QStringLiteral("confidence")).toString(), QStringLiteral("looks_good"));

    // A search row nothing was judged on says so with an empty band
    SearchFile searchFile;
    actual = toJson(searchFile).keys();
    QVERIFY(!actual.contains(QStringLiteral("metaSeeders")));
    actual << QStringLiteral("metaPeers") << QStringLiteral("metaSeeders");   // optional: counted torrent rows
    actual << QStringLiteral("media") << QStringLiteral("names") << QStringLiteral("comments")   // only when known
           << QStringLiteral("rating") << QStringLiteral("notesSearchRunning");
    actual.sort();
    QCOMPARE(fields("SearchResult"), actual);
    QCOMPARE(toJson(searchFile).value(QStringLiteral("confidence")).toString(), QString());
    FakeFileVerdict verdict;
    verdict.score = 35;
    verdict.band = Confidence::Caution;
    verdict.reasons = {{FakeReason::MultipleAich, 35}};
    searchFile.setFakeVerdict(verdict);
    const QJsonObject judged = toJson(searchFile);
    QCOMPARE(judged.value(QStringLiteral("fakeScore")).toInt(), 35);
    QCOMPARE(judged.value(QStringLiteral("confidence")).toString(), QStringLiteral("caution"));
    QCOMPARE(judged.value(QStringLiteral("fakeReasons")).toArray(),
             QJsonArray{QStringLiteral("multiple_aich")});

    const auto server = Server::fromAddressString(QStringLiteral("203.0.113.5"), 4661);
    QVERIFY(server);
    actual = toJson(*server).keys();
    actual.sort();
    QCOMPARE(fields("Server"), actual);
}

void tst_WebServer::api_playgroundIsLocalAndFollowsTheRestSwitch()
{
    QTemporaryDir config;
    QVERIFY(config.isValid());
    QVERIFY(QDir(config.path()).mkpath(QStringLiteral("webserver")));
    {
        QFile script(config.filePath(QStringLiteral("webserver/swagger-ui-bundle.js")));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("/* bundle */");
        QFile secret(config.filePath(QStringLiteral("webserver/other.js")));
        QVERIFY(secret.open(QIODevice::WriteOnly));
        secret.write("/* not for the docs route */");
    }
    Preferences prefs;
    prefs.setConfigDir(config.path());

    auto server = startServer(false, true, {}, [&prefs](WebServer& ws, WebServerConfig&) {
        ws.setPreferences(&prefs);
    });
    const uint16 port = server->port();

    // No key: it is a page.
    Response r = sendRaw(port, "GET", QStringLiteral("/api/v1/docs"));
    QCOMPARE(r.statusCode, 200);
    const QString page = QString::fromUtf8(r.rawBody);
    QVERIFY(page.contains(QStringLiteral("swagger-ui")));
    QVERIFY(page.contains(QStringLiteral("openapi.json")));
    // Nothing is fetched from anywhere else.
    QVERIFY(!page.contains(QStringLiteral("http://")));
    QVERIFY(!page.contains(QStringLiteral("https://")));
    QVERIFY(!page.contains(QStringLiteral("src=\"//")));

    r = sendRaw(port, "GET", QStringLiteral("/api/v1/docs/swagger-ui-bundle.js"));
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.rawBody, QByteArrayLiteral("/* bundle */"));
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/docs/swagger-ui.css")).statusCode, 404);   // not installed
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/docs/other.js")).statusCode, 404);         // not on the list
    server->stop();

    // REST off: no page, no document.
    auto off = startServer(true, false);
    QCOMPARE(sendRaw(off->port(), "GET", QStringLiteral("/api/v1/docs")).statusCode, 404);
    QCOMPARE(sendRaw(off->port(), "GET", QStringLiteral("/api/v1/openapi.json")).statusCode, 404);
    QCOMPARE(sendRaw(off->port(), "GET", QStringLiteral("/api/v1/health")).statusCode, 404);
}

void tst_WebServer::api_eventsStreamResumeAndReset()
{
    // A raw socket: the stream never ends, so a reply object would never finish.
    const auto open = [this](const QByteArray& extraHeaders, const QByteArray& query = {}) {
        auto socket = std::make_unique<QTcpSocket>();
        socket->connectToHost(QHostAddress::LocalHost, m_port);
        if (!socket->waitForConnected(3000))
            return socket;
        socket->write("GET /api/v1/events" + query + " HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Api-Key: "
                      + m_apiKey.toUtf8() + "\r\n" + extraHeaders + "\r\n");
        socket->flush();
        return socket;
    };
    const auto readUntil = [](QTcpSocket& socket, QByteArray& buffer, const QByteArray& marker) {
        QElapsedTimer timer;
        timer.start();
        while (!buffer.contains(marker) && timer.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            buffer += socket.readAll();
        }
        return buffer.contains(marker);
    };

    QCOMPARE(sendRequest("GET", QStringLiteral("/api/v1/events"), {}, false).statusCode, 401);
    QCOMPARE(m_webServer->eventStreamCount(), 0);

    auto live = open({});
    QByteArray got;
    QVERIFY2(readUntil(*live, got, "retry: 3000"), got.constData());
    QVERIFY(got.contains("200"));
    QVERIFY(got.toLower().contains("text/event-stream"));
    QCOMPARE(m_webServer->eventStreamCount(), 1);
    QCOMPARE(m_eventHub.listenerCount(), 1);

    m_eventHub.publish(QStringLiteral("downloads.changed"));
    QVERIFY(readUntil(*live, got, "event: downloads.changed"));
    const qint64 first = m_eventHub.lastId();
    const QByteArray idLine = QByteArray("id: ") + QByteArray::number(first);
    QVERIFY(got.contains(idLine));

    // Only the topics asked for.
    auto filtered = open({}, "?topics=search");
    QByteArray filteredGot;
    QVERIFY(readUntil(*filtered, filteredGot, "retry: 3000"));
    m_eventHub.publish(QStringLiteral("uploads.changed"));
    m_eventHub.publish(QStringLiteral("search.state"), QJsonObject{{QStringLiteral("searchID"), 7}});
    QVERIFY(readUntil(*filtered, filteredGot, "event: search.state"));
    QVERIFY(filteredGot.contains("\"searchID\":7"));
    QVERIFY(!filteredGot.contains("uploads.changed"));
    QVERIFY(readUntil(*live, got, "event: search.state"));
    QVERIFY(got.contains("uploads.changed"));

    // Resume: what came after the id is replayed, nothing before it.
    auto resumed = open("Last-Event-ID: " + QByteArray::number(first) + "\r\n");
    QByteArray resumedGot;
    QVERIFY(readUntil(*resumed, resumedGot, "event: search.state"));
    QVERIFY(resumedGot.contains("uploads.changed"));
    QVERIFY(!resumedGot.contains("downloads.changed"));
    QVERIFY(!resumedGot.contains("sync.reset"));

    // An id this ring never gave out: start over.
    auto stale = open("Last-Event-ID: 99999999\r\n");
    QByteArray staleGot;
    QVERIFY(readUntil(*stale, staleGot, "event: sync.reset"));

    QCOMPARE(m_webServer->eventStreamCount(), 4);
    live->disconnectFromHost();
    filtered->abort();
    resumed->abort();
    stale->abort();
    QTRY_COMPARE(m_webServer->eventStreamCount(), 0);
    QCOMPARE(m_eventHub.listenerCount(), 0);
    // Publishing to nobody is harmless.
    m_eventHub.publish(QStringLiteral("downloads.changed"));

    // The ring itself: a gap that fell out of it cannot be replayed.
    ApiEventHub hub;
    for (int i = 0; i < ApiEventHub::kCapacity + 10; ++i)
        hub.publish(QStringLiteral("x.y"));
    bool resetNeeded = false;
    QVERIFY(hub.since(5, resetNeeded).isEmpty());
    QVERIFY(resetNeeded);
    QCOMPARE(hub.since(hub.lastId() - 3, resetNeeded).size(), 3);
    QVERIFY(!resetNeeded);
}

// ---------------------------------------------------------------------------
// MCP
// ---------------------------------------------------------------------------

tst_WebServer::Response tst_WebServer::mcpPost(uint16 port, const QByteArray& body,
                                QList<std::pair<QByteArray, QByteArray>> headers)
{
    QJsonObject message = QJsonDocument::fromJson(body).object();
    QByteArray out = body;
    if (message.contains(QStringLiteral("id"))) {
        QJsonObject params = message.value(QStringLiteral("params")).toObject();
        params.insert(QStringLiteral("_meta"), QJsonObject{
            {QStringLiteral("io.modelcontextprotocol/protocolVersion"), QStringLiteral("2026-07-28")}});
        message.insert(QStringLiteral("params"), params);
        out = QJsonDocument(message).toJson(QJsonDocument::Compact);
        const QString method = message.value(QStringLiteral("method")).toString();
        headers.append({QByteArrayLiteral("MCP-Protocol-Version"), QByteArrayLiteral("2026-07-28")});
        headers.append({QByteArrayLiteral("Mcp-Method"), method.toUtf8()});
        if (method == QLatin1StringView("tools/call"))
            headers.append({QByteArrayLiteral("Mcp-Name"),
                            params.value(QStringLiteral("name")).toString().toUtf8()});
    }
    return sendRaw(port, "POST", QStringLiteral("/mcp"), out, "application/json", headers);
}

void tst_WebServer::mcp_isItsOwnSwitch()
{
    const QList<std::pair<QByteArray, QByteArray>> key{{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}};
    const QByteArray ping = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}";

    // Off by default, REST on or not.
    QCOMPARE(WebServerConfig().mcpEnabled, false);
    QCOMPARE(Preferences().webServerMcpEnabled(), false);
    QCOMPARE(mcpPost(m_port, ping, key).statusCode, 404);

    // On with REST off: the tools work, the REST routes do not exist.
    auto server = startServer(false, false, {}, [](WebServer&, WebServerConfig& config) {
        config.mcpEnabled = true;
    });
    const uint16 port = server->port();
    const Response r = mcpPost(port, ping, key);
    QCOMPARE(r.statusCode, 200);
    QCOMPARE(r.json.object().value(QStringLiteral("id")).toInt(), 1);
    QVERIFY(r.json.object().contains(QStringLiteral("result")));
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/stats"), {}, {}, key).statusCode, 404);
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/api/v1/docs")).statusCode, 404);
    QCOMPARE(sendRaw(port, "GET", QStringLiteral("/mcp"), {}, {}, key).statusCode, 405);
    QCOMPARE(sendRaw(port, "DELETE", QStringLiteral("/mcp"), {}, {}, key).statusCode, 405);

    // The preference reaches the config, and a change of it is a restart.
    Preferences prefs;
    WebServerConfig before = WebServerConfig::fromPreferences(prefs);
    prefs.setWebServerMcpEnabled(true);
    prefs.setWebServerMcpReadOnly(true);
    const WebServerConfig after = WebServerConfig::fromPreferences(prefs);
    QVERIFY(after.mcpEnabled && after.mcpReadOnly && !after.restApiEnabled);
    QVERIFY(!(before == after));
}

void tst_WebServer::mcp_discoverListAndCall()
{
    auto server = startServer(false, false, {}, [this](WebServer& ws, WebServerConfig& config) {
        config.mcpEnabled = true;
        ws.setApiBackend(&m_apiBackend);
    });
    const QList<std::pair<QByteArray, QByteArray>> key{
        {QByteArrayLiteral("Authorization"), "Bearer " + m_apiKey.toUtf8()}};
    const auto rpc = [&](const QByteArray& body) {
        return mcpPost(server->port(), body, key);
    };

    Response r = rpc("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\"}");
    QCOMPARE(r.statusCode, 200);
    QJsonObject result = r.json.object().value(QStringLiteral("result")).toObject();
    QCOMPARE(result.value(QStringLiteral("supportedVersions")).toArray(),
             QJsonArray{QStringLiteral("2026-07-28")});
    QVERIFY(result.value(QStringLiteral("capabilities")).toObject().contains(QStringLiteral("tools")));
    QVERIFY(!result.value(QStringLiteral("instructions")).toString().isEmpty());
    QVERIFY(result.value(QStringLiteral("instructions")).toString().size() <= 889);   // in every session's context

    // A notification gets no body.
    r = rpc("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\"}");
    QCOMPARE(r.statusCode, 202);
    QVERIFY(r.rawBody.isEmpty());

    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}");
    const QJsonArray tools = r.json.object().value(QStringLiteral("result")).toObject()
                                 .value(QStringLiteral("tools")).toArray();
    QVERIFY(tools.size() >= 30);
    qInfo("tools=%lld bytes=%lld", qint64(tools.size()), qint64(QJsonDocument(tools).toJson(QJsonDocument::Compact).size()));
    QSet<QString> names;
    for (const QJsonValue& v : tools) {
        const QJsonObject tool = v.toObject();
        const QString name = tool.value(QStringLiteral("name")).toString();
        names.insert(name);
        // Each tool is one operation of the table, schema and all.
        const api::Operation* op = m_webServer->api().findTool(name);
        QVERIFY2(op, qPrintable(name));
        // ...except the page size, which is smaller here than over REST.
        QJsonObject expected = api::inputSchema(*op);
        if (op->is(api::Paged)) {
            QJsonObject props = expected.value(QStringLiteral("properties")).toObject();
            QJsonObject limit = props.value(QStringLiteral("limit")).toObject();
            limit.insert(QStringLiteral("default"), 50);
            props.insert(QStringLiteral("limit"), limit);
            expected.insert(QStringLiteral("properties"), props);
        }
        QCOMPARE(tool.value(QStringLiteral("inputSchema")).toObject(), expected);
        QVERIFY2(tool.value(QStringLiteral("description")).toString().size() > 10, qPrintable(name));
        QCOMPARE(tool.value(QStringLiteral("annotations")).toObject()
                     .value(QStringLiteral("readOnlyHint")).toBool(), op->is(api::ReadOnly));
    }
    QVERIFY(names.contains(QStringLiteral("get_status")));
    QVERIFY(names.contains(QStringLiteral("search_start")));
    QVERIFY(names.contains(QStringLiteral("download_from_search")));
    for (const char* name : {"media_info", "kad_notes", "transfer_move", "shared_remove", "category_edit", "category_remove",
                             "usenet_edit", "download_a4af", "search_stop", "hoster_category"})
        QVERIFY2(names.contains(QLatin1StringView(name)), name);
    // Stopping the daemon is not something a model gets to do.
    for (const QString& name : std::as_const(names))
        QVERIFY2(!name.contains(QStringLiteral("shutdown")), qPrintable(name));

    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"get_status\",\"arguments\":{}}}");
    result = r.json.object().value(QStringLiteral("result")).toObject();
    QCOMPARE(result.value(QStringLiteral("isError")).toBool(), false);
    QVERIFY(result.value(QStringLiteral("structuredContent")).toObject().contains(QStringLiteral("ed2k")));
    const QJsonObject text = result.value(QStringLiteral("content")).toArray().at(0).toObject();
    QCOMPARE(text.value(QStringLiteral("type")).toString(), QStringLiteral("text"));
    QVERIFY(QJsonDocument::fromJson(text.value(QStringLiteral("text")).toString().toUtf8()).isObject());

    // A list comes back a model-sized page unless it asks for more.
    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"downloads_list\"}}");
    QCOMPARE(r.json.object().value(QStringLiteral("result")).toObject()
                 .value(QStringLiteral("structuredContent")).toObject()
                 .value(QStringLiteral("limit")).toInt(), 50);

    // A bad argument is the tool's error, readable by the model — not a protocol error.
    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"downloads_list\",\"arguments\":{\"colour\":\"red\"}}}");
    result = r.json.object().value(QStringLiteral("result")).toObject();
    QVERIFY(result.value(QStringLiteral("isError")).toBool());
    QVERIFY(result.value(QStringLiteral("content")).toArray().at(0).toObject()
                .value(QStringLiteral("text")).toString().contains(QStringLiteral("colour")));
    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"download_cancel\",\"arguments\":{\"hash\":\"00112233445566778899AABBCCDDEEFF\"}}}");
    QVERIFY(r.json.object().value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool());

    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{\"name\":\"no_such_tool\"}}");
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(), -32602);
    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"resources/list\"}");
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(), -32601);
    r = rpc("{not json");
    QCOMPARE(r.statusCode, 400);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(), -32700);
    // One message per POST.
    r = rpc("[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}]");
    QCOMPARE(r.statusCode, 400);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(), -32600);

    // A write tool does what the REST route does.
    m_apiBackend.calls.clear();
    r = rpc("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{\"name\":\"preferences_set\",\"arguments\":{\"maxDownload\":123}}}");
    QCOMPARE(r.json.object().value(QStringLiteral("result")).toObject().value(QStringLiteral("isError")).toBool(), false);
    QVERIFY(m_apiBackend.calls.contains(QStringLiteral("pref:maxDownload")));
}

void tst_WebServer::mcp_refusesStrangers()
{
    auto server = startServer(false, false, {}, [](WebServer&, WebServerConfig& config) {
        config.mcpEnabled = true;
        config.corsAllowedOrigins = {QStringLiteral("https://trusted.example")};
    });
    const QByteArray ping = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}";
    const QByteArray key = m_apiKey.toUtf8();
    const auto post = [&](const QList<std::pair<QByteArray, QByteArray>>& headers) {
        return mcpPost(server->port(), ping, headers)
            .statusCode;
    };

    QCOMPARE(post({}), 401);
    QCOMPARE(post({{"X-Api-Key", "wrong"}}), 401);
    QCOMPARE(post({{"X-Api-Key", key}}), 200);
    // A page of another site, even with the key in hand.
    QCOMPARE(post({{"X-Api-Key", key}, {"Origin", "https://evil.example"}}), 403);
    QCOMPARE(post({{"X-Api-Key", key}, {"Origin", "https://trusted.example"}}), 200);
}

void tst_WebServer::mcp_readOnlyMode()
{
    auto server = startServer(false, false, {}, [](WebServer&, WebServerConfig& config) {
        config.mcpEnabled = true;
        config.mcpReadOnly = true;
    });
    const QList<std::pair<QByteArray, QByteArray>> key{{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}};
    const auto rpc = [&](const QByteArray& body) {
        return mcpPost(server->port(), body, key)
            .json.object();
    };

    QSet<QString> names;
    for (const QJsonValue& v : rpc("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}")
                                   .value(QStringLiteral("result")).toObject()
                                   .value(QStringLiteral("tools")).toArray()) {
        QVERIFY(v.toObject().value(QStringLiteral("annotations")).toObject()
                    .value(QStringLiteral("readOnlyHint")).toBool());
        names.insert(v.toObject().value(QStringLiteral("name")).toString());
    }
    QVERIFY(names.contains(QStringLiteral("downloads_list")));
    QVERIFY(!names.contains(QStringLiteral("download_add")));
    QVERIFY(!names.contains(QStringLiteral("search_start")));

    // Not listed, and not callable by name either.
    const QJsonObject result = rpc("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"kad_stop\"}}")
                                   .value(QStringLiteral("result")).toObject();
    QVERIFY(result.value(QStringLiteral("isError")).toBool());
}

void tst_WebServer::mcp_stdioBridgeRoundTrip()
{
#ifndef EMULE_MCP_BRIDGE_PATH
    QSKIP("built without the path of emuleqt-mcp");
#else
    auto server = startServer(false, false, {}, [](WebServer&, WebServerConfig& config) {
        config.mcpEnabled = true;
    });
    const QString url = QStringLiteral("http://127.0.0.1:%1/mcp").arg(server->port());

    // The server lives in this event loop, so nothing here may block it.
    const auto run = [&](const QStringList& args, const QList<QByteArray>& lines, int expectReplies) {
        QProcess bridge;
        bridge.start(QStringLiteral(EMULE_MCP_BRIDGE_PATH), args);
        QList<QByteArray> replies;
        if (!QTest::qWaitFor([&] { return bridge.state() == QProcess::Running; }, 5000))
            return replies;
        for (const QByteArray& line : lines)
            bridge.write(line + '\n');
        QByteArray out;
        (void)QTest::qWaitFor([&] {
            out += bridge.readAllStandardOutput();
            return out.count('\n') >= expectReplies;
        }, 10000);
        bridge.closeWriteChannel();
        (void)QTest::qWaitFor([&] { return bridge.state() == QProcess::NotRunning; }, 5000);
        out += bridge.readAllStandardOutput();
        for (const QByteArray& line : out.split('\n')) {
            if (!line.trimmed().isEmpty())
                replies.append(line);
        }
        if (bridge.state() != QProcess::NotRunning)
            bridge.kill();
        bridge.waitForFinished(2000);
        return replies;
    };

    const QList<QByteArray> conversation{
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"server/discover\",\"params\":{\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}}}",
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\"}}}",
    };
    QList<QByteArray> replies = run({QStringLiteral("--url"), url, QStringLiteral("--api-key"), m_apiKey},
                                    conversation, 2);
    // Two requests, two answers; the notification gets none. stdout holds nothing else.
    QCOMPARE(replies.size(), 2);
    QSet<int> ids;
    bool sawTools = false;
    for (const QByteArray& line : std::as_const(replies)) {
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        QCOMPARE(o.value(QStringLiteral("jsonrpc")).toString(), QStringLiteral("2.0"));
        ids.insert(o.value(QStringLiteral("id")).toInt());
        sawTools = sawTools || o.value(QStringLiteral("result")).toObject().contains(QStringLiteral("tools"));
    }
    QCOMPARE(ids, (QSet<int>{1, 2}));
    QVERIFY(sawTools);

    // A client of the handshake revisions is told which revision would work.
    replies = run({QStringLiteral("--url"), url, QStringLiteral("--api-key"), m_apiKey},
                  {"{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\"}}"}, 1);
    QCOMPARE(replies.size(), 1);
    QJsonObject old = QJsonDocument::fromJson(replies.at(0)).object();
    QCOMPARE(old.value(QStringLiteral("id")).toInt(), 7);
    QCOMPARE(old.value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(), -32022);
    QVERIFY(old.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString()
                .contains(QStringLiteral("2026-07-28")));

    // A wrong key is told to the client as an error it can show, with the request's id.
    replies = run({QStringLiteral("--url"), url, QStringLiteral("--api-key"), QStringLiteral("wrong")},
                  {conversation.at(0)}, 1);
    QCOMPARE(replies.size(), 1);
    QJsonObject o = QJsonDocument::fromJson(replies.at(0)).object();
    QCOMPARE(o.value(QStringLiteral("id")).toInt(), 1);
    QVERIFY(o.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString()
                .contains(QStringLiteral("API key")));

    // Nobody listening: the same.
    server->stop();
    replies = run({QStringLiteral("--url"), url, QStringLiteral("--api-key"), m_apiKey},
                  {conversation.at(0)}, 1);
    QCOMPARE(replies.size(), 1);
    o = QJsonDocument::fromJson(replies.at(0)).object();
    QVERIFY(o.value(QStringLiteral("error")).toObject().value(QStringLiteral("message")).toString()
                .contains(QStringLiteral("not reachable")));
#endif
}

// docs/openapi.json is what people and tools read without a daemon at hand; it
// must be the document the server generates. Regenerate with
// EMULE_WRITE_OPENAPI=1 ./tst_WebServer api_checkedInOpenApiIsCurrent
void tst_WebServer::api_checkedInOpenApiIsCurrent()
{
#define EMULE_STR2(x) #x
#define EMULE_STR(x) EMULE_STR2(x)
    const QString path = QDir(QStringLiteral(EMULE_STR(EMULE_PROJECT_DATA_DIR)))
                             .absoluteFilePath(QStringLiteral("../docs/openapi.json"));
#undef EMULE_STR
#undef EMULE_STR2

    // The version line changes with every release; the contract does not.
    const auto withoutVersion = [](QJsonObject doc) {
        QJsonObject info = doc.value(QStringLiteral("info")).toObject();
        info.remove(QStringLiteral("version"));
        doc.insert(QStringLiteral("info"), info);
        return doc;
    };
    QJsonObject generated = m_webServer->openApiDocument();
#ifdef EMULE_HAVE_BITTORRENT
    // The checked-in contract is the default build's: without the BitTorrent routes
    QJsonObject paths = generated.value(QStringLiteral("paths")).toObject();
    for (const QString& key : paths.keys()) {
        if (key.startsWith(QLatin1StringView("/api/v1/torrents")))
            paths.remove(key);
    }
    generated.insert(QStringLiteral("paths"), paths);
    QJsonArray tags;
    for (const QJsonValue& tag : generated.value(QStringLiteral("tags")).toArray()) {
        if (tag.toObject().value(QStringLiteral("name")).toString() != QLatin1StringView("Torrents"))
            tags.append(tag);
    }
    generated.insert(QStringLiteral("tags"), tags);
#endif
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    // hoster uploads are local builds only: not in the public contract
    {
        QJsonObject p = generated.value(QStringLiteral("paths")).toObject();
        for (const QString& key : p.keys())
            if (key.startsWith(QLatin1StringView("/api/v1/hoster/upload")))
                p.remove(key);
        generated.insert(QStringLiteral("paths"), p);
    }
#endif

    if (qEnvironmentVariableIsSet("EMULE_WRITE_OPENAPI")) {
        QFile out(path);
        QVERIFY2(out.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(path));
        out.write(QJsonDocument(generated).toJson(QJsonDocument::Indented));
    }

    QFile file(path);
    QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(path));
    const QJsonObject stored = QJsonDocument::fromJson(file.readAll()).object();
    QVERIFY2(withoutVersion(stored) == withoutVersion(generated),
             "docs/openapi.json is stale: rerun this test with EMULE_WRITE_OPENAPI=1");
}

// There is no handshake: each request names its revision and mirrors it, the
// method and the tool name into headers.
void tst_WebServer::listen_refusesPortHeldOnLoopback()
{
    const QHostAddress loopback(QStringLiteral("127.0.0.1"));

    // Another program on 127.0.0.1:P. Retry until nothing else holds P elsewhere,
    // so the "holder gone" half cannot trip over a stranger.
    QTcpServer holder;
    quint16 port = 0;
    for (int attempt = 0; attempt < 10; ++attempt) {
        holder.close();
        QVERIFY(holder.listen(loopback, 0));
        port = holder.serverPort();
        if (heldLocalAddresses(QHostAddress(QHostAddress::Any), port) == QList<QHostAddress>{loopback})
            break;
    }
    QCOMPARE(heldLocalAddresses(QHostAddress(QHostAddress::Any), port), QList<QHostAddress>{loopback});
    QCOMPARE(heldLocalAddresses(QHostAddress(QHostAddress::AnyIPv4), port), QList<QHostAddress>{loopback});
    QVERIFY(heldLocalAddresses(QHostAddress(QHostAddress::AnyIPv6), port).isEmpty());
    // A specific address needs no probe, and port 0 has nothing to probe.
    QVERIFY(heldLocalAddresses(loopback, port).isEmpty());
    QVERIFY(heldLocalAddresses(QHostAddress(QHostAddress::Any), 0).isEmpty());

    const auto onAllInterfaces = [port](WebServer&, WebServerConfig& config) {
        config.listenAddress.clear();
        config.port = port;
    };
    {
        auto refused = startServer(false, true, {}, onAllInterfaces);
        QVERIFY(!refused->isRunning());
    }

    holder.close();
    QVERIFY(heldLocalAddresses(QHostAddress(QHostAddress::Any), port).isEmpty());
    auto server = startServer(false, true, {}, onAllInterfaces);
    QVERIFY(server->isRunning());
    QCOMPARE(server->port(), port);

    // A restart must not see its own old listener or connections as a stranger.
    QTcpSocket client;
    client.connectToHost(loopback, port);
    QVERIFY(client.waitForConnected(3000));
    WebServerConfig again = server->config();
    QVERIFY(server->start(again));
    QVERIFY(server->isRunning());
}

void tst_WebServer::listen_previewOnlyLeavesAHeldPort_data()
{
    QTest::addColumn<QString>("heldOn");
    QTest::newRow("loopback") << QStringLiteral("127.0.0.1");
    QTest::newRow("IPv4 wildcard") << QStringLiteral("0.0.0.0");
}

// Windows and macOS let a wildcard listen succeed beside the holder: the preview URL
// (127.0.0.1) and its token would then go to the other program.
void tst_WebServer::listen_previewOnlyLeavesAHeldPort()
{
    QFETCH(QString, heldOn);
    QTcpServer holder;
    QVERIFY(holder.listen(QHostAddress(heldOn), 0));
    const quint16 port = holder.serverPort();

    auto server = startServer(false, false, {}, [port](WebServer&, WebServerConfig& config) {
        config.listenAddress.clear();
        config.port = port;
    });
    QVERIFY(server->isRunning());
    QVERIFY(server->port() != 0);
    QVERIFY(server->port() != port);
    QCOMPARE(sendRaw(server->port(), "GET",
                     QStringLiteral("/api/v1/incoming?token=") + server->streamToken()).statusCode, 200);
}

void tst_WebServer::mcp_perRequestRevision()
{
    auto server = startServer(false, false, {}, [](WebServer&, WebServerConfig& config) {
        config.mcpEnabled = true;
    });
    const auto call = [&](const QByteArray& method, const QByteArray& extraParams,
                          QList<std::pair<QByteArray, QByteArray>> headers,
                          const QByteArray& version = "2026-07-28") {
        const QByteArray body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"" + method
            + "\",\"params\":{" + extraParams
            + "\"_meta\":{\"io.modelcontextprotocol/protocolVersion\":\"" + version + "\"}}}";
        headers.append({QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()});
        return sendRaw(server->port(), "POST", QStringLiteral("/mcp"), body, "application/json", headers);
    };
    const QList<std::pair<QByteArray, QByteArray>> good{{"MCP-Protocol-Version", "2026-07-28"}};
    const auto with = [&good](const char* method, const char* name = nullptr) {
        auto h = good;
        h.append({QByteArrayLiteral("Mcp-Method"), QByteArray(method)});
        if (name)
            h.append({QByteArrayLiteral("Mcp-Name"), QByteArray(name)});
        return h;
    };

    Response r = call("server/discover", {}, with("server/discover"));
    QCOMPARE(r.statusCode, 200);
    QJsonObject result = r.json.object().value(QStringLiteral("result")).toObject();
    QCOMPARE(result.value(QStringLiteral("resultType")).toString(), QStringLiteral("complete"));
    const QJsonArray versions = result.value(QStringLiteral("supportedVersions")).toArray();
    QCOMPARE(versions, QJsonArray{QStringLiteral("2026-07-28")});
    QVERIFY(result.value(QStringLiteral("capabilities")).toObject().contains(QStringLiteral("tools")));
    QCOMPARE(result.value(QStringLiteral("_meta")).toObject()
                 .value(QStringLiteral("io.modelcontextprotocol/serverInfo")).toObject()
                 .value(QStringLiteral("name")).toString(), QStringLiteral("emuleqt"));

    r = call("tools/list", {}, with("tools/list"));
    QCOMPARE(r.statusCode, 200);
    result = r.json.object().value(QStringLiteral("result")).toObject();
    QCOMPARE(result.value(QStringLiteral("resultType")).toString(), QStringLiteral("complete"));
    QVERIFY(result.value(QStringLiteral("tools")).toArray().size() >= 30);
    QVERIFY(result.value(QStringLiteral("ttlMs")).isDouble());   // required on list results
    QCOMPARE(result.value(QStringLiteral("cacheScope")).toString(), QStringLiteral("private"));
    // the schema states the page size a call without limit really gets
    for (const QJsonValue& t : result.value(QStringLiteral("tools")).toArray()) {
        if (t.toObject().value(QStringLiteral("name")).toString() != QStringLiteral("downloads_list"))
            continue;
        QCOMPARE(t.toObject().value(QStringLiteral("inputSchema")).toObject()
                     .value(QStringLiteral("properties")).toObject()
                     .value(QStringLiteral("limit")).toObject()
                     .value(QStringLiteral("default")).toInt(), 50);
    }

    r = call("tools/call", "\"name\":\"get_status\",\"arguments\":{},", with("tools/call", "get_status"));
    QCOMPARE(r.statusCode, 200);
    result = r.json.object().value(QStringLiteral("result")).toObject();
    QCOMPARE(result.value(QStringLiteral("resultType")).toString(), QStringLiteral("complete"));
    QCOMPARE(result.value(QStringLiteral("isError")).toBool(), false);

    // A revision we do not speak: said so, with the ones we do.
    r = call("tools/list", {}, {{"MCP-Protocol-Version", "2031-01-01"}, {"Mcp-Method", "tools/list"}},
             "2031-01-01");
    QCOMPARE(r.statusCode, 400);
    QJsonObject failure = r.json.object().value(QStringLiteral("error")).toObject();
    QCOMPARE(failure.value(QStringLiteral("code")).toInt(), -32022);
    QCOMPARE(failure.value(QStringLiteral("data")).toObject().value(QStringLiteral("requested")).toString(),
             QStringLiteral("2031-01-01"));
    QVERIFY(failure.value(QStringLiteral("data")).toObject().value(QStringLiteral("supported")).toArray()
                .contains(QStringLiteral("2026-07-28")));

    // A handshake-era client: no revision in the request at all. Same answer,
    // naming what it asked for.
    r = sendRaw(server->port(), "POST", QStringLiteral("/mcp"),
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\"}}",
                "application/json", {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 400);
    failure = r.json.object().value(QStringLiteral("error")).toObject();
    QCOMPARE(failure.value(QStringLiteral("code")).toInt(), -32022);
    QCOMPARE(failure.value(QStringLiteral("data")).toObject().value(QStringLiteral("requested")).toString(),
             QStringLiteral("2025-06-18"));
    QVERIFY(failure.value(QStringLiteral("message")).toString().contains(QStringLiteral("2026-07-28")));
    // Issue #21: the right revision in the handshake field is still refused, but told where it goes.
    r = sendRaw(server->port(), "POST", QStringLiteral("/mcp"),
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2026-07-28\"}}",
                "application/json", {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 400);
    failure = r.json.object().value(QStringLiteral("error")).toObject();
    QCOMPARE(failure.value(QStringLiteral("code")).toInt(), -32022);
    QVERIFY(failure.value(QStringLiteral("message")).toString()
                .contains(QStringLiteral("io.modelcontextprotocol/protocolVersion")));
    r = sendRaw(server->port(), "POST", QStringLiteral("/mcp"),
                "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}",
                "application/json", {{QByteArrayLiteral("X-Api-Key"), m_apiKey.toUtf8()}});
    QCOMPARE(r.statusCode, 400);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(),
             -32022);

    // Headers that disagree with the body, or are not there: refused before anything runs.
    const auto mismatch = [&](const Response& response) {
        return response.statusCode == 400
            && response.json.object().value(QStringLiteral("error")).toObject()
                   .value(QStringLiteral("code")).toInt() == -32020;
    };
    QVERIFY(mismatch(call("tools/list", {}, {})));
    QVERIFY(mismatch(call("tools/list", {}, good)));
    QVERIFY(mismatch(call("tools/list", {}, with("tools/call"))));
    QVERIFY(mismatch(call("tools/call", "\"name\":\"get_status\",", with("tools/call", "kad_stop"))));
    QVERIFY(mismatch(call("tools/call", "\"name\":\"get_status\",", with("tools/call"))));
    // The encoded form of a header value is the same name.
    r = call("tools/call", "\"name\":\"get_status\",",
             with("tools/call", QByteArray("=?base64?" + QByteArray("get_status").toBase64() + "?=").constData()));
    QCOMPARE(r.statusCode, 200);

    // A method we do not have is a 404 here, with the JSON-RPC error a client looks for.
    r = call("resources/list", {}, with("resources/list"));
    QCOMPARE(r.statusCode, 404);
    QCOMPARE(r.json.object().value(QStringLiteral("error")).toObject().value(QStringLiteral("code")).toInt(),
             -32601);
}

#include "tst_WebServer.moc"
