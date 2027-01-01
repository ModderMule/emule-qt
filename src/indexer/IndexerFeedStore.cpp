#include "pch.h"
/// @file IndexerFeedStore.cpp
/// @brief What a feed has already seen — implementation.

#include "IndexerFeedStore.h"

#include "prefs/Preferences.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTimeZone>

#include <yaml-cpp/yaml.h>

#include <algorithm>

namespace eMule::indexer {

namespace {

constexpr QLatin1StringView kItemsSuffix{".items.json"};

bool savePrivateFile(const QString& path, const QByteArray& data)
{
    const QString parentDir = QFileInfo(path).absolutePath();
    QDir().mkpath(parentDir);
    QFile::setPermissions(parentDir,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (file.write(data) != data.size()) {
        file.cancelWriting();
        return false;
    }
    if (!file.commit())
        return false;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

QJsonObject itemToJson(const IndexerResult& row)
{
    QJsonObject o{
        {QStringLiteral("id"), row.id},
        {QStringLiteral("indexer"), row.indexerName},
        {QStringLiteral("title"), row.title},
        {QStringLiteral("guid"), row.guid},
        {QStringLiteral("url"), row.downloadUrl.toString(QUrl::FullyEncoded)},
    };
    // only what is set: a plain tracker row stays short
    if (row.size > 0)
        o[QStringLiteral("size")] = row.size;
    if (row.published.isValid())
        o[QStringLiteral("published")] = row.published.toSecsSinceEpoch();
    if (!row.category.isEmpty())
        o[QStringLiteral("category")] = row.category;
    if (row.grabs >= 0)
        o[QStringLiteral("grabs")] = row.grabs;
    if (row.files >= 0)
        o[QStringLiteral("files")] = row.files;
    if (row.seeders >= 0)
        o[QStringLiteral("seeders")] = row.seeders;
    if (row.peers >= 0)
        o[QStringLiteral("peers")] = row.peers;
    if (!row.magnetUrl.isEmpty())
        o[QStringLiteral("magnet")] = row.magnetUrl.toString(QUrl::FullyEncoded);
    if (!row.infoHash.isEmpty())
        o[QStringLiteral("infoHash")] = row.infoHash;
    if (!row.coverUrl.isEmpty())
        o[QStringLiteral("cover")] = row.coverUrl.toString(QUrl::FullyEncoded);
    if (!row.audioLanguages.isEmpty())
        o[QStringLiteral("languages")] = row.audioLanguages.join(u',');
    if (!row.subtitleLanguages.isEmpty())
        o[QStringLiteral("subs")] = row.subtitleLanguages.join(u',');
    if (!row.resolution.isEmpty())
        o[QStringLiteral("resolution")] = row.resolution;
    if (!row.poster.isEmpty())
        o[QStringLiteral("poster")] = row.poster;
    if (!row.group.isEmpty())
        o[QStringLiteral("group")] = row.group;
    if (!row.password.isEmpty())
        o[QStringLiteral("password")] = row.password;
    if (row.passwordProtected)
        o[QStringLiteral("protected")] = true;
    if (row.passwordStated)
        o[QStringLiteral("passwordStated")] = true;
    if (row.payload != IndexerPayload::Unknown)
        o[QStringLiteral("payload")] = int(row.payload);
    if (!row.fileLink.isEmpty())
        o[QStringLiteral("link")] = row.fileLink;
    return o;
}

IndexerResult itemFromJson(const QJsonObject& o)
{
    IndexerResult row;
    row.id = o[QStringLiteral("id")].toString();
    row.indexerName = o[QStringLiteral("indexer")].toString();
    row.title = o[QStringLiteral("title")].toString();
    row.guid = o[QStringLiteral("guid")].toString();
    row.downloadUrl = QUrl(o[QStringLiteral("url")].toString(), QUrl::StrictMode);
    row.size = o[QStringLiteral("size")].toInteger();
    if (const qint64 at = o[QStringLiteral("published")].toInteger(); at > 0)
        row.published = QDateTime::fromSecsSinceEpoch(at, QTimeZone::UTC);
    row.category = o[QStringLiteral("category")].toString();
    row.grabs = o[QStringLiteral("grabs")].toInt(-1);
    row.files = o[QStringLiteral("files")].toInt(-1);
    row.seeders = o[QStringLiteral("seeders")].toInt(-1);
    row.peers = o[QStringLiteral("peers")].toInt(-1);
    row.magnetUrl = QUrl(o[QStringLiteral("magnet")].toString());
    row.infoHash = o[QStringLiteral("infoHash")].toString();
    row.coverUrl = QUrl(o[QStringLiteral("cover")].toString());
    row.audioLanguages = o[QStringLiteral("languages")].toString().split(u',', Qt::SkipEmptyParts);
    row.subtitleLanguages = o[QStringLiteral("subs")].toString().split(u',', Qt::SkipEmptyParts);
    row.resolution = o[QStringLiteral("resolution")].toString();
    row.poster = o[QStringLiteral("poster")].toString();
    row.group = o[QStringLiteral("group")].toString();
    row.password = o[QStringLiteral("password")].toString();
    row.passwordProtected = o[QStringLiteral("protected")].toBool();
    row.passwordStated = o[QStringLiteral("passwordStated")].toBool();
    const int payload = o[QStringLiteral("payload")].toInt();
    if (payload >= int(IndexerPayload::Usenet) && payload <= int(IndexerPayload::Ed3k))
        row.payload = IndexerPayload(payload);
    row.fileLink = o[QStringLiteral("link")].toString();
    return row;
}

} // namespace

QString feedSeenStateToString(FeedSeenState state)
{
    switch (state) {
    case FeedSeenState::Added:   return QStringLiteral("added");
    case FeedSeenState::Have:    return QStringLiteral("have");
    case FeedSeenState::Failed:  return QStringLiteral("failed");
    case FeedSeenState::Pending: return QStringLiteral("pending");
    case FeedSeenState::Seeded:  break;
    }
    return QStringLiteral("seeded");
}

FeedSeenState feedSeenStateFromString(const QString& text)
{
    const QString t = text.trimmed().toLower();
    if (t == QLatin1String("added"))
        return FeedSeenState::Added;
    if (t == QLatin1String("have"))
        return FeedSeenState::Have;
    if (t == QLatin1String("failed"))
        return FeedSeenState::Failed;
    if (t == QLatin1String("pending"))
        return FeedSeenState::Pending;

    // Anything unrecognised reads as seeded, which is the state that makes the
    // feed leave the row alone. An unknown marker from a newer build must not
    // become a reason to download something twice.
    return FeedSeenState::Seeded;
}

QString FeedState::linkSeedKey()
{
    return QStringLiteral("(file links)");
}

QString FeedState::urlSeedKey()
{
    // A leading colon cannot appear in an account name the user typed, and
    // IndexerConfig::key() case-folds rather than stripping punctuation, so this
    // can never collide with a real one.
    return QStringLiteral(":url");
}

void FeedState::recordSeen(const FeedSeenEntry& entry)
{
    for (auto& existing : seen) {
        if (existing.guid == entry.guid) {
            existing = entry;
            return;
        }
    }
    seen.append(entry);
}

const FeedSeenEntry* FeedState::find(const QString& guid) const
{
    for (const auto& entry : seen)
        if (entry.guid == guid)
            return &entry;
    return nullptr;
}

bool FeedState::hasSeeded(const QString& account) const
{
    return seededAccounts.contains(account, Qt::CaseInsensitive);
}

void FeedState::evict(int cap)
{
    if (cap <= 0 || seen.size() <= cap)
        return;

    // Oldest first. A missing timestamp sorts oldest, so a hand-edited entry is
    // the first to go rather than immortal.
    std::stable_sort(seen.begin(), seen.end(),
                     [](const FeedSeenEntry& a, const FeedSeenEntry& b) {
                         if (a.at.isValid() != b.at.isValid())
                             return !a.at.isValid();
                         return a.at < b.at;
                     });
    seen.erase(seen.begin(), seen.begin() + (seen.size() - cap));
}

QString IndexerFeedStore::directory()
{
    const QString dir = QDir(thePrefs.configDir()).filePath(QStringLiteral("Feeds"));
    QDir().mkpath(dir);
    QFile::setPermissions(dir,
                          QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    return dir;
}

QString IndexerFeedStore::pathFor(const IndexerFeed& feed)
{
    return QDir(directory()).filePath(feed.slug() + QStringLiteral(".yml"));
}

bool IndexerFeedStore::load(const IndexerFeed& feed, FeedState& out)
{
    const auto raw = BackgroundFileWriter::readFile(pathFor(feed));   // a queued save is newer
    if (!raw)
        return false;

    try {
        const YAML::Node root = YAML::Load(raw->toStdString());
        if (!root.IsMap())
            return false;

        FeedState state;
        state.name = QString::fromStdString(root["name"].as<std::string>(""));
        state.lastError = QString::fromStdString(root["lastError"].as<std::string>(""));
        state.lastMatched = root["lastMatched"].as<int>(0);
        if (const auto polled = root["lastPolled"]; polled) {
            state.lastPolled =
                QDateTime::fromSecsSinceEpoch(polled.as<qint64>(0), QTimeZone::UTC);
        }

        if (const auto accounts = root["seededAccounts"]; accounts && accounts.IsSequence()) {
            for (const auto& node : accounts)
                state.seededAccounts.append(QString::fromStdString(node.as<std::string>("")));
        }

        if (const auto entries = root["seen"]; entries && entries.IsSequence()) {
            for (const auto& node : entries) {
                if (!node.IsMap())
                    continue;
                FeedSeenEntry entry;
                entry.guid = QString::fromStdString(node["guid"].as<std::string>(""));
                if (entry.guid.isEmpty())
                    continue;
                entry.at = QDateTime::fromSecsSinceEpoch(node["at"].as<qint64>(0), QTimeZone::UTC);
                entry.state = feedSeenStateFromString(
                    QString::fromStdString(node["state"].as<std::string>("")));
                entry.attempts = node["attempts"].as<int>(0);
                entry.title = QString::fromStdString(node["title"].as<std::string>(""));
                state.seen.append(entry);
            }
        }

        out = state;
        return true;
    } catch (const YAML::Exception& ex) {
        // Deliberately not fatal, and deliberately not treated as "no history":
        // the caller gets false and seeds, which costs one skipped poll rather
        // than a queue full of a year's backlog.
        logWarning(QStringLiteral("Feeds: could not read the history for %1: %2")
                       .arg(feed.name, QString::fromStdString(ex.what())));
        return false;
    }
}

bool IndexerFeedStore::save(const IndexerFeed& feed, const FeedState& state)
{
    // made and written on the writer's thread (thousands of seen rows); state is shared
    BackgroundFileWriter::instance().writeProduced(pathFor(feed), [name = feed.name, state]() -> QByteArray {
        YAML::Emitter out;
        out << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << name.toStdString();
        out << YAML::Key << "lastPolled" << YAML::Value
            << (state.lastPolled.isValid() ? state.lastPolled.toSecsSinceEpoch() : qint64(0));
        out << YAML::Key << "lastError" << YAML::Value << state.lastError.toStdString();
        out << YAML::Key << "lastMatched" << YAML::Value << state.lastMatched;

        out << YAML::Key << "seededAccounts" << YAML::Value << YAML::BeginSeq;
        for (const auto& account : state.seededAccounts)
            out << account.toStdString();
        out << YAML::EndSeq;

        out << YAML::Key << "seen" << YAML::Value << YAML::BeginSeq;
        for (const auto& entry : state.seen) {
            out << YAML::BeginMap;
            out << YAML::Key << "guid" << YAML::Value << entry.guid.toStdString();
            out << YAML::Key << "at" << YAML::Value
                << (entry.at.isValid() ? entry.at.toSecsSinceEpoch() : qint64(0));
            out << YAML::Key << "state" << YAML::Value
                << feedSeenStateToString(entry.state).toStdString();
            if (entry.attempts > 0)
                out << YAML::Key << "attempts" << YAML::Value << entry.attempts;
            // Only for rows a person might want to read back. On a busy feed the
            // seeded entries outnumber the rest many times over.
            if (!entry.title.isEmpty() && entry.state != FeedSeenState::Seeded)
                out << YAML::Key << "title" << YAML::Value << entry.title.toStdString();
            out << YAML::EndMap;
        }
        out << YAML::EndSeq;
        out << YAML::EndMap;

        return QByteArray(out.c_str(), static_cast<qsizetype>(out.size()));
    }, &savePrivateFile);
    return true;
}

QString IndexerFeedStore::itemsPathFor(const IndexerFeed& feed)
{
    return QDir(directory()).filePath(feed.slug() + kItemsSuffix);
}

QList<IndexerResult> IndexerFeedStore::loadItems(const IndexerFeed& feed)
{
    QList<IndexerResult> items;
    const auto raw = BackgroundFileWriter::readFile(itemsPathFor(feed));   // a queued save is newer
    if (!raw)
        return items;
    const QJsonObject root = QJsonDocument::fromJson(*raw).object();
    if (root.value(QStringLiteral("version")).toInt() != 1)
        return items;
    const QJsonArray rows = root.value(QStringLiteral("items")).toArray();
    items.reserve(rows.size());
    for (const QJsonValue& v : rows) {
        IndexerResult row = itemFromJson(v.toObject());
        if (!row.id.isEmpty() && (row.downloadUrl.isValid() || !row.fileLink.isEmpty()))
            items.append(std::move(row));
    }
    return items;
}

void IndexerFeedStore::saveItems(const IndexerFeed& feed, const QList<IndexerResult>& items)
{
    BackgroundFileWriter::instance().writeProduced(itemsPathFor(feed), [items] {
        QJsonArray rows;
        for (const IndexerResult& row : items)
            rows.append(itemToJson(row));
        return QJsonDocument(QJsonObject{{QStringLiteral("version"), 1}, {QStringLiteral("items"), rows}})
            .toJson(QJsonDocument::Compact);
    }, &savePrivateFile);
}

void IndexerFeedStore::remove(const IndexerFeed& feed)
{
    const QString state = pathFor(feed);
    BackgroundFileWriter::instance().discard(state);
    QFile::remove(state);
    const QString items = itemsPathFor(feed);
    BackgroundFileWriter::instance().discard(items);
    QFile::remove(items);
}

void IndexerFeedStore::removeOrphans(const QList<IndexerFeed>& feeds)
{
    QSet<QString> keep;
    for (const auto& feed : feeds) {
        keep.insert(QFileInfo(pathFor(feed)).fileName());
        keep.insert(QFileInfo(itemsPathFor(feed)).fileName());
    }

    QDir dir(directory());
    const auto files = dir.entryList({QStringLiteral("*.yml"), u'*' + kItemsSuffix}, QDir::Files);
    for (const QString& name : files) {
        if (keep.contains(name))
            continue;
        BackgroundFileWriter::instance().discard(dir.filePath(name));
        QFile::remove(dir.filePath(name));
    }
}

} // namespace eMule::indexer
