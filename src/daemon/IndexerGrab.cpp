/// @file IndexerGrab.cpp
/// @brief Indexer result → its engine — implementation.

#include "IndexerGrab.h"

#include "BtBridge.h"
#include "IndexerCapsStore.h"
#include "IndexerClient.h"
#include "IndexerSearchList.h"
#include "PasswordFlagStore.h"
#include "UsenetBridge.h"
#include "UsenetSession.h"
#include "queue/UsenetQueue.h"
#include "prefs/Preferences.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"

#include <QCoreApplication>
#include <QSet>

#include <algorithm>
#include <optional>

namespace eMule {

namespace {

/// IPC's context, so the strings keep their translations
QString trIpc(const char* text)
{
    return QCoreApplication::translate("eMule::IpcClientHandler", text);
}

void addTorrentPayload(const QByteArray& payload, const IndexerGrabRequest& request,
                       const std::function<void(const IndexerGrabOutcome&)>& done)
{
    const QCborMap added = isMagnetPayload(payload)
                               ? BtBridge::addMagnetUri(QString::fromUtf8(payload), request.paused, request.category)
                               : BtBridge::addTorrentData(payload, request.paused, request.keptFiles, request.category);
    const int outcome = int(added.value(QStringLiteral("outcome")).toInteger(4));
    IndexerGrabOutcome out;
    out.target = IndexerGrabOutcome::Target::Torrent;
    out.ok = outcome == 0 || outcome == 1;   // added, or already there
    if (out.ok)
        out.id = added.value(QStringLiteral("id")).toString();
    else
        out.error = added.value(QStringLiteral("message")).toString();
    done(out);
}

void addNzbPayload(const QByteArray& payload, const QString& name, const QString& password,
                   const IndexerGrabRequest& request,
                   const std::optional<indexer::IndexerSearchList::GrabSource>& source,
                   const std::function<void(const IndexerGrabOutcome&)>& done)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        done({.error = QCoreApplication::translate("eMule::IpcClientHandler", "The Usenet engine is not running.")});
        return;
    }
    // A grab is a person clicking Download, so the feed's password arrives as
    // a Manual one and outranks the NZB's own metadata: the indexer knows
    // the release, the NZB says whatever its poster wrote.
    const usenet::UsenetOrigin origin = source ? indexerOrigin(*source) : usenet::UsenetOrigin{};
    QString addError;
    usenet::UsenetAddOutcome outcome = usenet::UsenetAddOutcome::Failed;
    const QString itemId = usenet::theUsenetSession->queue()->addNzb(
        payload, name, addError,
        {.force = request.force, .password = password.isEmpty() ? request.entryPassword : password,
         .category = request.category, .priority = request.priority, .paused = request.paused,
         .keptFiles = request.keptFiles, .keptEntries = request.keptEntries, .origin = origin},
        &outcome);
    UsenetBridge::noteAdd(usenet::UsenetAddOrigin::IndexerGrab, outcome);
    done({.target = IndexerGrabOutcome::Target::Usenet, .ok = !itemId.isEmpty(), .id = itemId,
          .error = addError, .usenetOutcome = int(outcome)});
}

} // namespace

usenet::UsenetOrigin indexerOrigin(const indexer::IndexerSearchList::GrabSource& source)
{
    usenet::UsenetOrigin origin;
    origin.indexerName = source.indexerName;
    origin.guid = source.guid;
    origin.title = source.title;
    origin.failureUrl = indexer::IndexerClient::failureUrlFor(source.downloadUrl).toString(QUrl::FullyEncoded);
    return origin;
}

bool isMagnetPayload(const QByteArray& payload)
{
    return payload.startsWith("magnet:");
}

bool isTorrentPayload(const QByteArray& payload)
{
    qsizetype i = 0;
    while (i < payload.size() && QChar::isSpace(uchar(payload.at(i))))
        ++i;
    return i < payload.size() && payload.at(i) == 'd';
}

IndexerStartResult startIndexerSearch(indexer::IndexerQuery query, bool torrents, const QStringList& only)
{
    if (!indexer::theIndexerSearchList)
        return {.error = QCoreApplication::translate("eMule::IpcClientHandler", "The daemon is still starting.")};
    query.text = query.text.trimmed();
    query.season = query.season.trimmed();
    query.episode = query.episode.trimmed();
    query.imdbId.removeIf([](QChar c) { return !c.isDigit(); });
    query.minSize = std::max<qint64>(0, query.minSize);
    query.maxSize = std::max<qint64>(0, query.maxSize);
    if (query.mode.isEmpty())
        query.mode = indexer::kModeSearch.toString();
    if (query.text.isEmpty() && query.categories.isEmpty() && query.imdbId.isEmpty())
        return {.error = QCoreApplication::translate("eMule::IpcClientHandler", "Enter something to search for.")};

    const IndexerKind wanted = torrents ? IndexerKind::Torznab : IndexerKind::Newznab;
    if (!indexer::theIndexerSearchList->hasEnabledAccount(wanted)) {
        return {.error = torrents
                             ? QCoreApplication::translate("eMule::IpcClientHandler", "No torrent indexer is configured.")
                             : QCoreApplication::translate("eMule::IpcClientHandler", "No Usenet indexer is configured."),
                .noIndexer = true};
    }
    QString error;
    const quint32 id = indexer::theIndexerSearchList->startSearch(query, wanted, only, error);
    return {.id = id, .error = id ? QString() : error};
}

void grabIndexerResult(const IndexerGrabRequest& request,
                       std::function<void(const IndexerGrabOutcome&)> done)
{
    // the Usenet engine is checked once the payload says it is an .nzb
    if (!indexer::theIndexerSearchList) {
        done({.error = QCoreApplication::translate("eMule::IpcClientHandler", "No indexer is configured.")});
        return;
    }
    // the row, for a replacement NZB should this one fail
    auto source = indexer::theIndexerSearchList->grabSource(request.searchId, request.resultId);
    indexer::theIndexerSearchList->grab(
        request.searchId, request.resultId,
        [request, source = std::move(source), done = std::move(done)](
            bool ok, const QByteArray& payload, const QString& name, const QString& password,
            const QString& error) {
        if (!ok || payload.isEmpty()) {
            done({.error = error.isEmpty() ? QCoreApplication::translate("eMule::IpcClientHandler", "The indexer returned no NZB.") : error});
            return;
        }
        // Torznab row: to the Torrents tab
        if (isTorrentPayload(payload) || isMagnetPayload(payload))
            addTorrentPayload(payload, request, done);
        else
            addNzbPayload(payload, name, password, request, source, done);
    });
}

QString saveIndexerConfigs(const QList<IndexerConfig>& configs)
{
    if (configs.size() > Preferences::kMaxIndexers)
        return trIpc("At most %1 indexers can be configured.").arg(Preferences::kMaxIndexers);

    QSet<QString> seen;
    for (const IndexerConfig& config : configs) {
        if (config.name.trimmed().isEmpty())
            return trIpc("An indexer needs a name.");
        if (!config.apiUrl().isValid())
            return trIpc("\"%1\" is not a usable URL for %2.").arg(config.url, config.name);
        if (seen.contains(config.key()))
            return trIpc("Two indexers are called \"%1\".").arg(config.name.trimmed());
        seen.insert(config.key());
    }

    // Drop the caps sidecar of an account the user removed, so a later account
    // that happens to reuse the name does not inherit a stranger's categories.
    for (const auto& existing : thePrefs.indexers()) {
        if (seen.contains(existing.key()))
            continue;
        indexer::IndexerCapsStore::remove(existing);
        if (indexer::theIndexerSearchList)
            indexer::theIndexerSearchList->passwordFlags()->forget(
                indexer::slugForSource(existing.displayName()));
    }

    thePrefs.setIndexers(configs);
    if (!thePrefs.save())
        return trIpc("Could not write preferences.yml.");
    return {};
}

QString storedIndexerKey(const IndexerConfig& config)
{
    const auto sameOrigin = [](const QUrl& a, const QUrl& b) {   // scheme and host: lower case already
        const auto port = [](const QUrl& u) { return u.port(u.scheme() == QLatin1StringView("https") ? 443 : 80); };
        return a.scheme() == b.scheme() && a.host() == b.host() && port(a) == port(b);
    };
    for (const auto& stored : thePrefs.indexers()) {
        if (stored.key() != config.key())
            continue;
        if (stored.apiKey.isEmpty() || sameOrigin(stored.apiUrl(), config.apiUrl()))
            return stored.apiKey;
        logWarning(QStringLiteral("Indexer \"%1\": the stored API key is not used for another address, enter it again")
                       .arg(config.displayName()));
        return {};
    }
    return {};
}

QString testIndexerAccount(const IndexerConfig& config,
                           std::function<void(const IndexerTestOutcome&)> done)
{
    if (!indexer::theIndexerSearchList)
        return trIpc("The daemon is still starting.");
    if (!config.apiUrl().isValid())
        return trIpc("\"%1\" is not a usable URL.").arg(config.url);

    indexer::theIndexerSearchList->probeCaps(
        config, [done = std::move(done)](bool ok, const indexer::IndexerCaps& caps, const QString& error) {
        IndexerTestOutcome out{.ok = ok};
        if (!ok) {
            out.error = error;
        } else if (caps.serverTitle.isEmpty()) {
            // what the indexer calls itself + what it can do: the right account answered
            out.message = trIpc("Connected. %1 categories.").arg(caps.categories.size());
        } else {
            out.message = trIpc("%1 — %2 categories.")
                              .arg(argStr(caps.serverTitle), argStr(caps.categories.size()));
        }
        done(out);
    });
    return {};
}

} // namespace eMule
