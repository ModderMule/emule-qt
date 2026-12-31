#include "pch.h"
/// @file MetaResultActions.cpp
/// @brief Actions on eNode torrent/Usenet/web/container search rows, including the login detour.

#include "utils/ArchiveContentsIpc.h"
#include "utils/Clipboard.h"
#include "utils/FileDialogs.h"
#include "utils/MetaResultActions.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"
#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/SearchResultsModel.h"
#include "dialogs/MetaAccountDialog.h"
#include "dialogs/WebLinksDialog.h"
#include "enodemeta/LinkContainer.h"
#include "prefs/Preferences.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/Log.h"
#include "utils/NzbAdd.h"
#include "utils/StatusBarNotifier.h"
#include "utils/TorrentLinks.h"

#include <QApplication>
#include <QCborArray>
#include <QCborMap>
#include <QDir>
#include <QFile>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

namespace eMule {

using namespace Ipc;

namespace {

/// FileDialogs key: torrents, NZBs and link containers each keep their own folder
QString saveKey(const MetaResultActions::Row& row)
{
    if (row.isNzb())
        return QStringLiteral("nzbSave");
    return row.isContainer() ? QStringLiteral("containerSave") : QStringLiteral("torrentSave");
}

QString safeName(QString name, const MetaResultActions::Row& row)
{
    static const QString bad = QStringLiteral("\\/:*?\"<>|");
    for (QChar& c : name)
        if (bad.contains(c) || c.unicode() < 0x20)
            c = u'_';
    name = name.trimmed();
    if (name.isEmpty())
        name = QStringLiteral("release");
    if (row.isNzb())
        return name + QStringLiteral(".nzb");
    // a container keeps the extension its page gave; the fetch may correct it
    if (row.isContainer())
        return enodemeta::containerFormat(name).isEmpty() ? name + QStringLiteral(".dlc") : name;
    return name + QStringLiteral(".torrent");
}

QString fileFilter(const MetaResultActions::Row& row)
{
    if (row.isNzb())
        return MetaResultActions::tr("NZB files (*.nzb)");
    if (row.isContainer())
        return MetaResultActions::tr("Link containers (*.dlc *.ccf *.rsdf)");
    return MetaResultActions::tr("Torrent files (*.torrent)");
}

QString saveTitle(const MetaResultActions::Row& row)
{
    if (row.isNzb())
        return MetaResultActions::tr("Save NZB File");
    if (row.isContainer())
        return MetaResultActions::tr("Save Link Container");
    return MetaResultActions::tr("Save Torrent File");
}

} // namespace

MetaResultActions::MetaResultActions(IpcClient* ipc, QWidget* parentWidget)
    : QObject(parentWidget)
    , m_ipc(ipc)
    , m_parent(parentWidget)
{
}

void MetaResultActions::downloadUsenet(quint32 searchID, const QList<Row>& rows, int category,
                                       QPointer<SearchResultsModel> model)
{
    // one request per NZB: a second one for the same release would only be refused
    QList<Row> requests;
    QHash<QString, qsizetype> byRelease;
    for (const Row& row : rows) {
        if (!row.isNzb())
            continue;
        SearchResultRow probe;
        probe.hash = row.hash;
        probe.metaKind = row.kind;
        const QString release = probe.usenetReleaseKey();
        if (release.isEmpty() || !byRelease.contains(release)) {
            if (!release.isEmpty())
                byRelease.insert(release, requests.size());
            requests.append(row);
            continue;
        }
        requests[byRelease.value(release)].siblingHashes.append(row.hash);
    }
    for (const Row& row : std::as_const(requests))
        sendDownload(searchID, row, category, /*force*/ false, model);
}

void MetaResultActions::saveMetaFiles(quint32 searchID, const QList<Row>& rows)
{
    if (rows.isEmpty())
        return;
    // asked up front: a dialog after the fetch would open from an IPC reply
    if (rows.size() == 1) {
        const Row& row = rows.first();
        const QString path = FileDialogs::saveFile(
            m_parent, saveKey(row), saveTitle(row), safeName(row.name, row), fileFilter(row));
        if (path.isEmpty())
            return;
        fetchAndSave(searchID, row, path, false);
        return;
    }

    const QString dir = FileDialogs::folder(m_parent, saveKey(rows.first()), tr("Save Files To"), {},
                                            QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
    if (dir.isEmpty())
        return;
    for (const Row& row : rows)
        fetchAndSave(searchID, row, dir, true);
}

void MetaResultActions::showWebLinks(quint32 searchID, const QList<Row>& rows)
{
    for (const Row& row : rows)
        fetchAndShowLinks(searchID, row);
}

void MetaResultActions::downloadWebLinks(quint32 searchID, const QList<Row>& rows)
{
    if (!Ed2kLinkImporter::hosterReady()) {
        showWebLinks(searchID, rows);
        return;
    }
    for (const Row& row : rows)
        fetchAndDownloadLinks(searchID, row);
}

void MetaResultActions::copyMagnets(const QList<Row>& rows)
{
    QStringList links;
    for (const Row& row : rows)
        if (!row.magnet.isEmpty())
            links << row.magnet;
    if (links.isEmpty())
        return;
    eMule::Clipboard::setText(links.join(u'\n'));
    StatusBarNotifier::post(tr("Copied %n magnet link(s) to the clipboard.", nullptr, int(links.size())));
}

void MetaResultActions::handOverMagnets(const QList<Row>& rows)
{
    QStringList links;
    for (const Row& row : rows)
        if (!row.magnet.isEmpty())
            links << row.magnet;
    if (!Ed2kLinkImporter::torrentsReady() || !Ed2kLinkImporter::sendTorrentLinks(links, m_parent))
        copyMagnets(rows);
}

void MetaResultActions::addTorrents(quint32 searchID, const QList<Row>& rows)
{
    if (!Ed2kLinkImporter::torrentsReady()) {
        saveMetaFiles(searchID, rows);
        return;
    }
    // one add per torrent: a second one would only be a duplicate
    QList<Row> requests;
    QHash<QString, qsizetype> byTorrent;
    for (const Row& row : rows) {
        SearchResultRow probe;
        probe.hash = row.hash;
        probe.metaKind = row.kind;
        const QString key = probe.metaReleaseKey();
        if (key.isEmpty() || row.keptFiles || !byTorrent.contains(key)) {
            if (!key.isEmpty() && !row.keptFiles)
                byTorrent.insert(key, requests.size());
            requests.append(row);
            continue;
        }
        requests[byTorrent.value(key)].siblingHashes.append(row.hash);
    }
    for (const Row& row : std::as_const(requests))
        fetchAndAddTorrent(searchID, row);
}

void MetaResultActions::openContainers(quint32 searchID, const QList<Row>& rows)
{
    if (!Ed2kLinkImporter::hosterReady()) {
        saveMetaFiles(searchID, rows);
        return;
    }
    for (const Row& row : rows)
        fetchAndOpenContainer(searchID, row);
}

void MetaResultActions::saveIndexerFiles(quint32 searchID, const QList<IndexerFile>& rows)
{
    if (rows.isEmpty())
        return;
    // asked up front: a dialog after the fetch would open from an IPC reply
    if (rows.size() == 1) {
        const IndexerFile& row = rows.first();
        Row probe;
        probe.name = row.title;
        probe.kind = row.usenet ? 3 : 1;
        const QString path = FileDialogs::saveFile(
            m_parent, saveKey(probe), saveTitle(probe), safeName(row.title, probe), fileFilter(probe));
        if (path.isEmpty())
            return;
        fetchAndSaveIndexer(searchID, row, path, false);
        return;
    }

    const QString dir = FileDialogs::folder(
        m_parent, QString::fromLatin1(rows.first().usenet ? "nzbSave" : "torrentSave"), tr("Save Files To"), {},
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
    if (dir.isEmpty())
        return;
    for (const IndexerFile& row : rows)
        fetchAndSaveIndexer(searchID, row, dir, true);
}

void MetaResultActions::copyIndexerMagnets(quint32 searchID, const QList<IndexerFile>& rows)
{
    if (rows.isEmpty())
        return;
    // one clipboard copy once every row answered, in row order
    struct Pending {
        QStringList links;
        qsizetype left = 0;
    };
    auto pending = std::make_shared<Pending>();
    pending->links.resize(rows.size());
    pending->left = rows.size();
    QPointer<MetaResultActions> self(this);
    for (qsizetype i = 0; i < rows.size(); ++i) {
        fetchIndexerMagnet(searchID, rows.at(i), [self, pending, i, title = rows.at(i).title](const QString& magnet) {
            pending->links[i] = magnet;
            if (magnet.isEmpty())
                logWarning(QStringLiteral("Search: no magnet link for \"%1\"").arg(title));
            if (--pending->left > 0 || !self)
                return;
            QList<Row> found;
            for (const QString& link : std::as_const(pending->links))
                if (!link.isEmpty())
                    found.append(Row{.magnet = link});
            if (found.isEmpty())
                self->warn(tr("The selected results have no magnet link."));
            else
                copyMagnets(found);
        });
    }
}

void MetaResultActions::manageAccount(const QString& serverAddr, const QString& serverName)
{
    if (auto dlg = m_dialogs.value(serverAddr)) {
        dlg->raise();
        dlg->activateWindow();
        return;
    }
    QCborMap meta{{QStringLiteral("serverAddr"), serverAddr}, {QStringLiteral("serverName"), serverName}};
    auto* dlg = new MetaAccountDialog(m_ipc, meta, MetaAccountDialog::Purpose::Manage, m_parent);
    dlg->open();
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void MetaResultActions::sendDownload(quint32 searchID, const Row& row, int category, bool force,
                                     QPointer<SearchResultsModel> model)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage msg(IpcMsgType::DownloadMetaResult);
    msg.append(static_cast<qint64>(searchID));
    msg.append(row.hash);
    msg.append(force);
    msg.append(static_cast<qint64>(category));
    msg.append(qint64(0));   // priority: normal
    msg.append(false);       // paused
    msg.append(row.ref);
    msg.append(QCborValue(QCborArray::fromStringList(row.siblingHashes)));
    const bool entries = !row.keptEntries.isEmpty() || !row.entryPassword.isEmpty();
    if (row.unchecked) {
        QCborArray unchecked;
        for (const int f : *row.unchecked)
            unchecked.append(f);
        msg.append(QCborValue(unchecked));
    } else if (entries) {
        msg.append(QCborValue());   // field 8 absent: not chosen
    }
    if (entries) {
        msg.append(ArchiveContentsIpc::entriesToCbor(row.keptEntries));   // field 9
        msg.append(row.entryPassword);                                   // field 10
    }

    QPointer<MetaResultActions> self(this);
    m_ipc->sendRequest(std::move(msg), [self, searchID, row, category, model](const IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (resp.fieldBool(0)) {
            StatusBarNotifier::post(tr("Queued \"%1\" for Usenet download.").arg(row.name));
            if (model) {
                // part of the NZB queued: only the picked rows are downloading
                SearchResultRow probe;
                probe.hash = row.hash;
                probe.metaKind = row.kind;
                const bool part = (row.unchecked && !row.unchecked->isEmpty())
                                  || (!row.unchecked && thePrefs.usenetMetaSelectedFileOnly()
                                      && !probe.isUsenetWholeSet());
                if (part) {
                    QHash<QString, int> picked{{row.hash, 2}};
                    for (const QString& h : row.siblingHashes)
                        picked.insert(h, 2);
                    model->updateKnownTypes(picked);
                } else {
                    model->setUsenetReleaseKnownType(row.hash, 2);   // Downloading, every row of the NZB
                }
            }
            return;
        }

        const QCborMap meta = resp.fieldMap(3);
        const auto retry = [self, searchID, row, category, model] {
            if (self)
                self->sendDownload(searchID, row, category, false, model);
        };
        if (self->handleAuth(meta, retry))
            return;

        const auto outcome = static_cast<gui::NzbAddOutcome>(resp.fieldInt(2));
        const QString reason = resp.fieldString(1);
        // in the queue already: mark the NZB's rows, or the clicked one stays plain.
        // AlreadyDownloaded is left alone, it may be a cancel as well (3 vs 4).
        if (model && outcome == gui::NzbAddOutcome::Duplicate)
            model->setUsenetReleaseKnownType(row.hash, 2);
        // one event-loop turn: never a modal inside the reply's own stack
        QTimer::singleShot(0, self, [self, searchID, row, category, model, outcome, reason] {
            if (!self)
                return;
            if (gui::isAskableNzbOutcome(outcome)) {
                const bool again = QMessageBox::question(
                    self->m_parent, tr("Download"), tr("%1\n\nDownload it again?").arg(reason),
                    QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes;
                if (again && self)
                    self->sendDownload(searchID, row, category, true, model);
                return;
            }
            self->warn(tr("Could not queue \"%1\": %2").arg(row.name, reason));
        });
    });
}

void MetaResultActions::fetchMeta(quint32 searchID, const Row& row, const QString& failText,
                                  std::function<void(const QCborMap& data)> onData,
                                  std::function<bool(const QString& reason)> onFail, bool inspect,
                                  std::function<void()> onCancel)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    IpcMessage msg(IpcMsgType::FetchMetaFile);
    msg.append(static_cast<qint64>(searchID));
    msg.append(row.hash);
    msg.append(row.ref);
    msg.append(inspect);
    if (!row.siblingHashes.isEmpty())
        msg.append(QCborValue(QCborArray::fromStringList(row.siblingHashes)));

    QPointer<MetaResultActions> self(this);
    m_ipc->sendRequest(std::move(msg), [self, searchID, row, failText, onData, onFail, inspect,
                                        onCancel](const IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            const auto retry = [self, searchID, row, failText, onData, onFail, inspect, onCancel] {
                if (self)
                    self->fetchMeta(searchID, row, failText, onData, onFail, inspect, onCancel);
            };
            const QString reason = resp.fieldString(1);
            if (!self->handleAuth(resp.fieldMap(2), retry, onCancel) && !(onFail && onFail(reason)))
                self->warn(failText.arg(row.name, reason));
            return;
        }
        onData(resp.fieldMap(1));
    });
}

void MetaResultActions::fetchAndSave(quint32 searchID, const Row& row, const QString& path, bool pathIsDir)
{
    QPointer<MetaResultActions> self(this);
    fetchMeta(searchID, row, tr("Could not download \"%1\": %2"), [self, row, path, pathIsDir](const QCborMap& data) {
        if (!self)
            return;
        if (const QString magnet = data.value(QStringLiteral("magnet")).toString(); !magnet.isEmpty()) {
            Row own = row;
            own.magnet = magnet;
            copyMagnets({own});
            return;
        }
        const QByteArray content = data.value(QStringLiteral("content")).toByteArray();
        QString target = path;
        const QString served = data.value(QStringLiteral("fileName")).toString();
        if (pathIsDir) {
            QString name = served;
            if (name.isEmpty() || name.contains(u'/') || name.contains(u'\\'))
                name = safeName(row.name, row);
            target = QDir(path).filePath(name);
        } else if (row.isContainer()) {
            // the format is only known now: a .ccf saved as .dlc would not open
            const QString want = enodemeta::containerFormat(served);
            const QString have = enodemeta::containerFormat(target);
            if (!want.isEmpty() && !have.isEmpty() && want != have)
                target = target.chopped(have.size()) + want;
        }
        QFile file(target);
        if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size()) {
            self->warn(tr("Could not write %1: %2").arg(QDir::toNativeSeparators(target), file.errorString()));
            return;
        }
        StatusBarNotifier::post(tr("Saved %1").arg(QDir::toNativeSeparators(target)));
    });
}

void MetaResultActions::fetchAndShowLinks(quint32 searchID, const Row& row)
{
    QPointer<MetaResultActions> self(this);
    fetchMeta(searchID, row, tr("Could not fetch the links of \"%1\": %2"), [self, row](const QCborMap& data) {
        if (!self)
            return;
        const QCborMap links = data.value(QStringLiteral("links")).toMap();
        if (links.value(QStringLiteral("links")).toArray().isEmpty()) {
            self->warn(tr("\"%1\" holds no links.").arg(row.name));
            return;
        }
        const QByteArray content = data.value(QStringLiteral("content")).toByteArray();
        const QString fileName = data.value(QStringLiteral("fileName")).toString();
        // one event-loop turn: never a dialog inside the reply's own stack
        QTimer::singleShot(0, self, [self, row, links, content, fileName] {
            if (!self)
                return;
            auto* dlg = new WebLinksDialog(row.name, links, content, fileName, self->m_ipc, self->m_parent);
            dlg->setAttribute(Qt::WA_DeleteOnClose);
            dlg->show();
        });
    });
}

void MetaResultActions::fetchAndDownloadLinks(quint32 searchID, const Row& row)
{
    QPointer<MetaResultActions> self(this);
    fetchMeta(searchID, row, tr("Could not fetch the links of \"%1\": %2"), [self, row](const QCborMap& data) {
        if (!self)
            return;
        // mirrors of one file share its number: one download a file, the core tries them in order
        const QList<QStringList> files = WebLinksDialog::mirrorsByFile(
            data.value(QStringLiteral("links")).toMap().value(QStringLiteral("links")).toArray());
        if (files.isEmpty()) {
            self->warn(tr("\"%1\" holds no links.").arg(row.name));
            return;
        }
        // one event-loop turn: switching tabs and any warning stay out of the reply's stack
        QTimer::singleShot(0, self, [self, row, files] {
            if (!self)
                return;
            // the row's name is the package: its files under one root, in one folder
            if (Ed2kLinkImporter::sendHosterLinks(files, self->m_parent, row.name))
                StatusBarNotifier::post(tr("Added %n file(s) of \"%1\" to the Hoster tab.", nullptr,
                                           int(files.size())).arg(row.name));
            else
                self->warn(tr("Could not add the links of \"%1\": downloads from hosters are off.")
                               .arg(row.name));
        });
    });
}

void MetaResultActions::fetchAndAddTorrent(quint32 searchID, const Row& row)
{
    QPointer<MetaResultActions> self(this);
    // the .torrent is gone or refused: the row's magnet still names it. Log only, no window.
    const auto viaMagnet = [self, row](const QString& reason) {
        if (!self || row.magnet.isEmpty() || !Ed2kLinkImporter::sendTorrentLinks({row.magnet}, self->m_parent))
            return false;
        logWarning(QStringLiteral("Search: no .torrent for \"%1\" from the server (%2), added via magnet link")
                       .arg(row.name, reason));
        return true;
    };
    fetchMeta(searchID, row, tr("Could not download \"%1\": %2"), [self, row, viaMagnet](const QCborMap& data) {
        if (!self)
            return;
        // an indexer's link that leads to a magnet
        if (const QString magnet = data.value(QStringLiteral("magnet")).toString(); !magnet.isEmpty()) {
            Row own = row;
            own.magnet = magnet;
            QTimer::singleShot(0, self, [self, own] {
                if (self)
                    self->handOverMagnets({own});
            });
            return;
        }
        const QByteArray content = data.value(QStringLiteral("content")).toByteArray();
        QString name = data.value(QStringLiteral("fileName")).toString();
        if (name.isEmpty() || name.contains(u'/') || name.contains(u'\\'))
            name = safeName(row.name, row);
        // the Details window's choice, else the file rows' own files (absent = whole torrent)
        QList<int> wanted;
        if (row.keptFiles) {
            wanted = *row.keptFiles;
        } else {
            for (const QCborValue& v : data.value(QStringLiteral("rowFiles")).toArray())
                wanted.append(int(v.toInteger(-1)));
        }
        // one event-loop turn: the handler may ask or warn, never inside the reply's own stack
        QTimer::singleShot(0, self, [self, row, viaMagnet, name, content, wanted] {
            if (self && !Ed2kLinkImporter::sendTorrentFile(name, content, self->m_parent, wanted)
                && !viaMagnet(QStringLiteral("empty torrent")) && self)
                self->warn(tr("Could not add \"%1\": the torrent is empty.").arg(row.name));
        });
    }, [self, row, viaMagnet](const QString& reason) {
        if (!self || row.magnet.isEmpty())
            return false;
        QTimer::singleShot(0, self, [self, row, viaMagnet, reason] {
            if (!viaMagnet(reason) && self)
                self->warn(tr("Could not download \"%1\": %2").arg(row.name, reason));
        });
        return true;
    });
}

void MetaResultActions::fetchAndOpenContainer(quint32 searchID, const Row& row)
{
    QPointer<MetaResultActions> self(this);
    fetchMeta(searchID, row, tr("Could not download \"%1\": %2"), [self, row](const QCborMap& data) {
        if (!self)
            return;
        const QByteArray content = data.value(QStringLiteral("content")).toByteArray();
        QString name = data.value(QStringLiteral("fileName")).toString();
        if (name.isEmpty() || name.contains(u'/') || name.contains(u'\\'))
            name = safeName(row.name, row);
        // one event-loop turn: switching tabs and any warning stay out of the reply's stack
        QTimer::singleShot(0, self, [self, row, name, content] {
            if (self && !Ed2kLinkImporter::sendHosterContainer(name, content, self->m_parent))
                self->warn(tr("Could not open \"%1\": downloads from hosters are off.").arg(row.name));
        });
    });
}

void MetaResultActions::fetchAndSaveIndexer(quint32 searchID, const IndexerFile& row, const QString& path,
                                            bool pathIsDir)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage msg(IpcMsgType::InspectIndexerResult);
    msg.append(static_cast<qint64>(searchID));
    msg.append(row.resultId);
    msg.append(true);   // raw: the file, unparsed
    QPointer<MetaResultActions> self(this);
    m_ipc->sendRequest(std::move(msg), [self, row, path, pathIsDir](const IpcMessage& resp) {
        if (!self || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            self->warn(tr("Could not download \"%1\": %2").arg(row.title, resp.fieldString(1)));
            return;
        }
        const QCborMap data = resp.fieldMap(1);
        const QString kind = data.value(QStringLiteral("kind")).toString();
        // the indexer had only a magnet: that is the file for another client
        if (kind == QLatin1String("magnet")) {
            Row m;
            m.magnet = data.value(QStringLiteral("magnet")).toString();
            copyMagnets({m});
            return;
        }
        if (path.isEmpty()) {
            self->warn(tr("\"%1\" has no magnet link.").arg(row.title));
            return;
        }
        Row probe;
        probe.name = row.title;
        probe.kind = kind == QLatin1String("nzb") ? 3 : 1;
        QString target = pathIsDir ? QDir(path).filePath(safeName(row.title, probe)) : path;
        // a dialog that guessed .nzb for a torrent (or the reverse): the served kind wins
        if (!pathIsDir) {
            const QString want = probe.isNzb() ? QStringLiteral(".nzb") : QStringLiteral(".torrent");
            const QString other = probe.isNzb() ? QStringLiteral(".torrent") : QStringLiteral(".nzb");
            if (target.endsWith(other, Qt::CaseInsensitive))
                target = target.chopped(other.size()) + want;
        }
        const QByteArray content = data.value(QStringLiteral("content")).toByteArray();
        QFile file(target);
        if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size()) {
            self->warn(tr("Could not write %1: %2").arg(QDir::toNativeSeparators(target), file.errorString()));
            return;
        }
        StatusBarNotifier::post(tr("Saved %1").arg(QDir::toNativeSeparators(target)));
    });
}

void MetaResultActions::fetchIndexerMagnet(quint32 searchID, const IndexerFile& row,
                                           std::function<void(const QString&)> done)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        done({});
        return;
    }
    IpcMessage msg(IpcMsgType::InspectIndexerResult);
    msg.append(static_cast<qint64>(searchID));
    msg.append(row.resultId);
    msg.append(true);   // raw: the magnet, or the .torrent's info hashes
    m_ipc->sendRequest(std::move(msg), [row, done = std::move(done)](const IpcMessage& resp) {
        if (!resp.isValid() || !resp.fieldBool(0)) {
            done({});
            return;
        }
        const QCborMap data = resp.fieldMap(1);
        if (data.value(QStringLiteral("kind")).toString() == QLatin1String("magnet")) {
            done(data.value(QStringLiteral("magnet")).toString());
            return;
        }
        QString name = data.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            name = row.title;
        QString magnet = eMule::gui::torrentMagnetLink(data.value(QStringLiteral("infoHashV1")).toString(), name);
        const QString v2 = data.value(QStringLiteral("infoHashV2")).toString();
        if (magnet.isEmpty() && !v2.isEmpty())   // v2-only torrent
            magnet = QStringLiteral("magnet:?xt=urn:btmh:1220%1&dn=%2")
                         .arg(v2, QString::fromUtf8(QUrl::toPercentEncoding(name)));
        done(magnet);
    });
}

void MetaResultActions::showDetails(quint32 searchID, const Row& row,
                                    const MetaResultDetailDialog::RowInfo& info,
                                    DetailsDownload onDownload)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    QPointer<MetaResultDetailDialog> dlg = openDetails(info, std::move(onDownload));
    fetchMeta(searchID, row, {}, [dlg, row](const QCborMap& data) {
        if (!dlg)
            return;
        QCborMap details = data;
        details.insert(QStringLiteral("kind"), row.isNzb() ? QStringLiteral("nzb") : QStringLiteral("torrent"));
        dlg->setDetails(details);
    }, [dlg](const QString& reason) {
        if (dlg)
            dlg->setError(reason);
        return true;
    }, true, [dlg] {
        if (dlg)
            dlg->setError(tr("Login cancelled: the file was not fetched."));
    });
}

void MetaResultActions::showIndexerDetails(quint32 searchID, const QString& resultId,
                                           const MetaResultDetailDialog::RowInfo& info,
                                           DetailsDownload onDownload)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    QPointer<MetaResultDetailDialog> dlg = openDetails(info, std::move(onDownload));
    IpcMessage msg(IpcMsgType::InspectIndexerResult);
    msg.append(static_cast<qint64>(searchID));
    msg.append(resultId);
    m_ipc->sendRequest(std::move(msg), [dlg](const IpcMessage& resp) {
        if (!dlg || !resp.isValid())
            return;
        if (!resp.fieldBool(0)) {
            dlg->setError(resp.fieldString(1));
            return;
        }
        dlg->setDetails(resp.fieldMap(1));
    });
}

bool MetaResultActions::handleAuth(const QCborMap& meta, std::function<void()> retry,
                                   std::function<void()> onCancel)
{
    const auto status = static_cast<MetaStatus>(meta.value(QStringLiteral("status")).toInteger());
    if (status != MetaStatus::AuthRequired && status != MetaStatus::AccountInactive)
        return false;
    const QString server = meta.value(QStringLiteral("serverAddr")).toString();
    if (server.isEmpty())
        return false;

    m_retries[server].append({std::move(retry), std::move(onCancel)});
    if (auto dlg = m_dialogs.value(server)) {
        dlg->updateMeta(meta);
        return true;
    }

    // opened one turn later — never from inside the IPC reply
    QPointer<MetaResultActions> self(this);
    QTimer::singleShot(0, this, [self, meta, server] {
        if (!self || self->m_dialogs.value(server))
            return;
        auto* dlg = new MetaAccountDialog(self->m_ipc, meta, MetaAccountDialog::Purpose::Download,
                                          self->m_parent);
        self->m_dialogs.insert(server, dlg);
        connect(dlg, &QDialog::finished, self, [self, server](int result) {
            if (!self)
                return;
            self->m_dialogs.remove(server);
            const auto retries = self->m_retries.take(server);
            for (const auto& r : retries) {
                if (result == QDialog::Accepted)
                    r.retry();
                else if (r.onCancel)
                    r.onCancel();
            }
        });
        dlg->open();
    });
    return true;
}

void MetaResultActions::warn(const QString& text)
{
    QPointer<QWidget> parent = m_parent;
    QTimer::singleShot(0, qApp, [parent, text] {
        QMessageBox::warning(parent, tr("Search"), text);
    });
}

MetaResultDetailDialog* MetaResultActions::openDetails(const MetaResultDetailDialog::RowInfo& info,
                                                       DetailsDownload onDownload)
{
    auto* dlg = new MetaResultDetailDialog(info, m_parent);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    if (onDownload)
        connect(dlg, &MetaResultDetailDialog::downloadRequested, this, std::move(onDownload));
    // Images / NFO tabs: fetched only once opened
    QPointer<MetaResultDetailDialog> guard(dlg);
    // Archive tab: looked up in ed3k once opened (hoster.md §6.1)
    ArchiveContentsIpc::attach(dlg->archiveView(), m_ipc, [guard] {
        return guard ? guard->archiveRequest() : std::pair<QString, QCborMap>{};
    }, info.name);
    connect(dlg, &MetaResultDetailDialog::imagesRequested, this,
            [this, guard](const QString& token, const QString& coverUrl) {
        if (!m_ipc || !m_ipc->isConnected()) {
            if (guard)
                guard->setPreviewImagesError(tr("Not connected to the core."));
            return;
        }
        IpcMessage msg(IpcMsgType::FetchNzbImages);
        msg.append(token);
        msg.append(coverUrl);
        m_ipc->sendRequest(std::move(msg), [guard](const IpcMessage& resp) {
            if (!guard)
                return;
            if (!resp.isValid())
                guard->setPreviewImagesError({});
            else if (!resp.fieldBool(0))
                guard->setPreviewImagesError(resp.fieldString(1));
            else
                guard->setPreviewImages(resp.fieldMap(1));
        });
    });
    connect(dlg, &MetaResultDetailDialog::nfoRequested, this, [this, guard](const QString& token) {
        if (!m_ipc || !m_ipc->isConnected()) {
            if (guard)
                guard->setPreviewNfoError(tr("Not connected to the core."));
            return;
        }
        IpcMessage msg(IpcMsgType::FetchNzbNfo);
        msg.append(token);
        m_ipc->sendRequest(std::move(msg), [guard](const IpcMessage& resp) {
            if (!guard)
                return;
            if (!resp.isValid())
                guard->setPreviewNfoError({});
            else if (!resp.fieldBool(0))
                guard->setPreviewNfoError(resp.fieldString(1));
            else
                guard->setPreviewNfo(resp.fieldMap(1));
        });
    });
    dlg->show();
    return dlg;
}

} // namespace eMule
