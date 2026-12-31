#include "pch.h"
/// @file TorrentListModel.cpp
/// @brief Model for the Torrents tab — implementation.

#include "controls/TorrentListModel.h"
#include "controls/ChangedRows.h"

#include "utils/FileTypeIcons.h"
#include "utils/ShareRatio.h"
#include "utils/StringUtils.h"
#include "app/SkinIcons.h"
#include "utils/ArgStr.h"
#include "utils/ClientIcons.h"

#include <QSet>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QIcon>
#include <QLocale>


#include <algorithm>
#include <limits>
#include <utility>
#include "utils/DateTimeFormat.h"

namespace eMule {

namespace {

/// #261: transports a torrent may use (BtI2pMode), then ed3k when joined
QList<TransferNet> torrentNetworks(const TorrentRow& r)
{
    QList<TransferNet> nets;
    if (r.i2pMode != 1)
        nets << TransferNet::Public;
    if (r.i2pMode != 0)
        nets << TransferNet::I2p;
    if (r.ed3kJoined)
        nets << TransferNet::Ed3k;
    appendNetworks(nets, r.otherNets);
    appendCandidateNets(nets, r.candidates);   // #320
    return nets;
}

/// Status sort order: busy first, then waiting, then done, then broken.
int stateRank(TorrentState s)
{
    switch (s) {
    case TorrentState::Downloading:         return 0;
    case TorrentState::DownloadingMetadata: return 1;
    case TorrentState::CheckingFiles:       return 2;
    case TorrentState::CheckingResume:      return 3;
    case TorrentState::Moving:              return 4;
    case TorrentState::Queued:              return 5;
    case TorrentState::Paused:              return 6;
    case TorrentState::Seeding:             return 7;
    case TorrentState::Finished:            return 8;
    case TorrentState::Error:               return 9;
    }
    return 10;
}

QString countWithTotal(int connected, int total)
{
    return total >= 0 ? QStringLiteral("%1 (%2)").arg(connected).arg(total)
                      : QString::number(connected);
}

} // namespace

QString torrentStateName(TorrentState state)
{
    switch (state) {
    case TorrentState::Queued:              return TorrentListModel::tr("Queued");
    case TorrentState::CheckingFiles:       return TorrentListModel::tr("Checking files");
    case TorrentState::DownloadingMetadata: return TorrentListModel::tr("Getting metadata");
    case TorrentState::Downloading:         return TorrentListModel::tr("Downloading");
    case TorrentState::Finished:            return TorrentListModel::tr("Completed");
    case TorrentState::Seeding:             return TorrentListModel::tr("Seeding");
    case TorrentState::CheckingResume:      return TorrentListModel::tr("Checking resume data");
    case TorrentState::Paused:              return TorrentListModel::tr("Paused");
    case TorrentState::Error:               return TorrentListModel::tr("Error");
    case TorrentState::Moving:              return TorrentListModel::tr("Moving");
    }
    return TorrentListModel::tr("Unknown");
}

QString torrentStatusName(const TorrentRow& row)
{
    // MFC: a part file is "Downloading" only while a source transfers, else "Waiting"
    if (row.state == TorrentState::Downloading && row.rateDown <= 0)
        return TorrentListModel::tr("Waiting");
    return torrentStateName(row.state);
}

bool torrentStateActive(TorrentState state)
{
    switch (state) {
    case TorrentState::CheckingFiles:
    case TorrentState::DownloadingMetadata:
    case TorrentState::Downloading:
    case TorrentState::CheckingResume:
    case TorrentState::Moving:
        return true;
    default:
        return false;
    }
}

QString torrentFilePriorityName(int priority)
{
    // the Files tab's words, under its context
    if (priority <= 0)
        return QCoreApplication::translate("eMule::TorrentListsPane", "Skip");
    if (priority <= 2)
        return QCoreApplication::translate("eMule::TorrentListsPane", "Low");
    if (priority <= 4)
        return QCoreApplication::translate("eMule::TorrentListsPane", "Normal");
    if (priority <= 6)
        return QCoreApplication::translate("eMule::TorrentListsPane", "High");
    return QCoreApplication::translate("eMule::TorrentListsPane", "Maximum");
}

double TorrentRow::ratio() const
{
    return shareRatio(uploaded, downloaded, haveBytes);
}

bool TorrentRow::isComplete() const
{
    return state == TorrentState::Finished || state == TorrentState::Seeding;
}

TorrentRow torrentRowFromCbor(const QCborMap& m)
{
    auto str = [&m](const char* k) { return m.value(QLatin1StringView(k)).toString(); };
    auto i64 = [&m](const char* k, qint64 def = 0) {
        return m.value(QLatin1StringView(k)).toInteger(def);
    };
    auto i32 = [&](const char* k, int def = 0) { return static_cast<int>(i64(k, def)); };
    auto flag = [&m](const char* k) { return m.value(QLatin1StringView(k)).toBool(); };

    TorrentRow r;
    r.id = str("id");
    r.name = str("name");
    r.savePath = str("savePath");
    r.state = static_cast<TorrentState>(std::clamp(i32("state"), 0, int(TorrentState::Moving)));
    r.size = i64("size");
    r.done = i64("done");
    r.progress = m.value(QLatin1StringView("progress")).toDouble();
    r.moveProgress = m.value(QLatin1StringView("moveProgress")).toDouble(-1);
    r.category = std::max(0, i32("category"));
    r.tracker = m.value(QStringLiteral("tracker")).toString();
    r.rateDown = i64("rateDown");
    r.rateUp = i64("rateUp");
    r.peers = i32("peers");
    r.seeds = i32("seeds");
    r.peersTotal = i32("peersTotal", -1);
    r.seedsTotal = i32("seedsTotal", -1);
    r.downloaded = i64("downloaded");
    r.uploaded = i64("uploaded");
    r.sessionUploaded = i64("sessionUploaded");
    r.failedBytes = i64("failedBytes");
    r.error = str("error");
    r.hashV1 = str("hashV1");
    r.hashV2 = str("hashV2");
    r.paused = flag("paused");
    r.hasMetadata = flag("hasMetadata");
    r.isPrivate = flag("private");
    r.i2p = flag("i2p");
    r.i2pMode = i32("i2pMode", r.i2p ? 1 : 0);   // older core: the flag alone
    r.ed3kJoined = flag("ed3kJoined");
    r.otherNets = networkTags(m.value(QLatin1StringView("ed3kNets")).toArray());
    r.candidates = TransferCandidate::listOf(m.value(QLatin1StringView("candidates")).toArray());   // #320
    r.addedAt = i64("addedAt");
    r.completedAt = i64("completedAt");
    r.seedingSeconds = i64("seedingSeconds");
    r.queuePosition = i32("queuePosition", -1);
    r.pieceMap = m.value(QLatin1StringView("pieceMap")).toByteArray();
    r.lackMap = m.value(QLatin1StringView("lackMap")).toByteArray();
    r.pieces = i32("pieces");
    r.pieceLength = i32("pieceLength");
    r.numFiles = i32("numFiles");
    r.eta = i64("eta", -1);
    r.comment = str("comment");
    r.creator = str("creator");
    r.createdAt = i64("createdAt");
    r.lastActivity = i64("lastActivity");
    r.activeSeconds = i64("activeSeconds");
    r.haveBytes = i64("haveBytes");
    r.totalSize = i64("totalSize");
    r.availability = m.value(QLatin1StringView("availability")).toDouble(-1);
    if (r.name.isEmpty())
        r.name = r.hashV1.isEmpty() ? r.id : r.hashV1;   // magnet without dn, no metadata yet
    return r;
}

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

QModelIndex TorrentListModel::index(int row, int column, const QModelIndex& parent) const
{
    if (column < 0 || column >= ColCount || row < 0 || row >= rowCount(parent.siblingAtColumn(0)))
        return {};
    if (!parent.isValid())
        return createIndex(row, column, quintptr(0));
    if (parent.internalId() == 0)
        return createIndex(row, column, childId(m_keys[size_t(parent.row())], -1));
    return createIndex(row, column, childId(keyOf(parent), nodeOf(parent)));
}

Qt::ItemFlags TorrentListModel::flags(const QModelIndex& index) const
{
    Qt::ItemFlags f = QAbstractItemModel::flags(index);
    if (index.isValid())
        f |= Qt::ItemIsDragEnabled;   // onto a category tab; a file stands for its torrent
    return f;
}

QModelIndex TorrentListModel::parent(const QModelIndex& child) const
{
    if (!child.isValid() || child.internalId() == 0)
        return {};
    const int folder = parentNodeOf(child);
    if (folder < 0) {
        const int row = rowOfKey(keyOf(child));
        return row < 0 ? QModelIndex{} : createIndex(row, 0, quintptr(0));
    }
    const FileSet* set = fileSetOf(child);
    if (!set || folder >= set->tree.nodes.size())
        return {};
    const PathTree::Node& n = set->tree.nodes.at(folder);
    return createIndex(n.row, 0, childId(keyOf(child), n.parent));
}

int TorrentListModel::rowCount(const QModelIndex& parent) const
{
    if (!parent.isValid())
        return count();
    if (parent.column() != 0)
        return 0;
    const FileSet* set = fileSetOf(parent);
    if (!set)
        return 0;
    if (parent.internalId() == 0)
        return int(set->tree.roots.size());
    const int node = nodeOf(parent);
    return node < 0 ? 0 : int(set->tree.nodes.at(node).children.size());
}

int TorrentListModel::columnCount(const QModelIndex& /*parent*/) const
{
    return ColCount;
}

bool TorrentListModel::hasChildren(const QModelIndex& parent) const
{
    if (!parent.isValid())
        return count() > 0;
    if (parent.column() != 0)
        return false;
    if (parent.internalId() != 0)
        return rowCount(parent) > 0;   // a folder
    const TorrentRow* r = rowAt(parent.row());
    // the arrow shows before the files are loaded
    return r && r->numFiles > 1;
}

bool TorrentListModel::canFetchMore(const QModelIndex& parent) const
{
    if (!parent.isValid() || parent.internalId() != 0)
        return false;
    const TorrentRow* r = rowAt(parent.row());
    return r && r->numFiles > 1 && !m_files.contains(m_keys[size_t(parent.row())]);
}

void TorrentListModel::fetchMore(const QModelIndex& parent)
{
    if (canFetchMore(parent))
        emit filesWanted(idAt(parent.row()));
}

QVariant TorrentListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid())
        return {};
    if (index.internalId() != 0) {
        const TorrentRow* parentRow = parentRowOf(index);
        const FileSet* set = fileSetOf(index);
        const int node = nodeOf(index);
        if (!parentRow || node < 0)
            return {};
        const PathTree::Node& n = set->tree.nodes.at(node);
        return n.item >= 0 ? fileData(*parentRow, set->files[size_t(n.item)], index.column(), role)
                           : folderData(*parentRow, n, set->sums[size_t(node)], index.column(), role);
    }
    const TorrentRow* r = rowAt(index.row());
    if (!r)
        return {};

    if (index.column() == ColProgress && role >= kTorrentBarRole && role <= kTorrentBarMoveRole)
        return barData(*r, role);

    switch (role) {
    case Qt::DisplayRole:
        if (index.column() == ColNetworks)
            return transferNetsCell(torrentNetworks(*r), role);
        return displayData(*r, index.column());
    case Qt::UserRole:
        return sortData(*r, index.column());
    case Qt::DecorationRole:
        // as the Transfer window: the file's type; a folder for a multi-file torrent
        if (index.column() == ColName) {
            static const QIcon folder = skinIcon(QStringLiteral(":/icons/FolderOpen.ico"));
            return r->numFiles > 1 ? folder : fileTypeIconForName(r->name);
        }
        if (index.column() == ColNetworks)
            return transferNetsCell(torrentNetworks(*r), role);
        return {};
    case Qt::TextAlignmentRole:
        switch (index.column()) {
        case ColSize: case ColDone: case ColDownSpeed: case ColUpSpeed:
        case ColSeeds: case ColPeers: case ColRatio: case ColEta:
        case ColUploaded: case ColSessionUploaded: case ColDownloaded:
            return int(Qt::AlignRight | Qt::AlignVCenter);
        default:
            return {};
        }
    case Qt::ForegroundRole:
        if (r->state == TorrentState::Error)
            return QVariant::fromValue(QColor(200, 0, 0));
        if (r->state == TorrentState::Paused)
            return QVariant::fromValue(QColor(0x88, 0x88, 0x88));
        return {};
    case Qt::ToolTipRole:
        if (index.column() == ColName) {
            QString tip = r->name;
            if (!r->savePath.isEmpty())
                tip += QLatin1Char('\n') + r->savePath;
            if (r->isPrivate)
                tip += QLatin1Char('\n') + tr("Private torrent (no DHT, PEX or LSD)");
            if (r->i2pMode == 1)
                tip += QLatin1Char('\n') + tr("I2P only");
            return tip;
        }
        if (index.column() == ColNetworks)
            return r->candidates.isEmpty() ? transferNetsText(torrentNetworks(*r))
                                           : QString(transferNetsText(torrentNetworks(*r)) + u'\n' + candidatesText(r->candidates));
        if (index.column() == ColStatus && !r->error.isEmpty())
            return r->error;
        if (index.column() == ColProgress) {
            return tr("%1% — %2 of %3 pieces")
                .arg(formatPercent(r->progress * 100.0))
                .arg(qRound(r->progress * r->pieces))
                .arg(r->pieces);
        }
        return {};
    default:
        return {};
    }
}

QVariant TorrentListModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (section) {
    case ColName:      return tr("Name");
    case ColSize:      return tr("Size");
    case ColDone:      return tr("Completed");
    case ColProgress:  return tr("Progress");
    case ColStatus:    return tr("Status");
    case ColDownSpeed: return tr("Down Speed");
    case ColUpSpeed:   return tr("Up Speed");
    case ColSeeds:     return tr("Seeds");
    case ColPeers:     return tr("Peers");
    case ColRatio:     return tr("Ratio");
    case ColEta:       return tr("Remaining");
    case ColAdded:     return tr("Added");
    case ColUploaded:  return tr("Uploaded");
    case ColSessionUploaded: return tr("Uploaded (Session)");
    case ColDownloaded: return tr("Downloaded");
    case ColNetworks:  return tr("Networks");
    case ColCategory:  return tr("Category");
    case ColTracker:   return tr("Tracker");
    default:           return {};
    }
}

void TorrentListModel::setCategoryNames(QStringList names)
{
    if (m_categoryNames == names)
        return;
    m_categoryNames = std::move(names);
    // one column's text: no reset, the selection and expanded rows stay
    if (!m_rows.empty())
        emit dataChanged(index(0, ColCategory), index(count() - 1, ColCategory), {Qt::DisplayRole});
}

void TorrentListModel::applyRows(const QList<TorrentRow>& rows, const QStringList& removed, bool full)
{
    const QSet<QString> gone(removed.cbegin(), removed.cend());
    QHash<QString, qsizetype> incoming;
    incoming.reserve(rows.size());
    for (qsizetype i = 0; i < rows.size(); ++i)
        incoming.insert(rows[i].id, i);

    // Departed, bottom-up and a run at a time
    const auto left = [&](int row) {
        const QString& id = m_rows[size_t(row)].id;
        return (full || gone.contains(id)) && !incoming.contains(id);
    };
    for (int last = count() - 1; last >= 0; --last) {
        if (!left(last))
            continue;
        int first = last;
        while (first > 0 && left(first - 1))
            --first;
        beginRemoveRows({}, first, last);
        for (int row = first; row <= last; ++row)
            m_files.remove(m_keys[size_t(row)]);
        m_rows.erase(m_rows.begin() + first, m_rows.begin() + last + 1);
        m_keys.erase(m_keys.begin() + first, m_keys.begin() + last + 1);
        endRemoveRows();
        last = first;
    }

    // Survivors in place; taken out of `incoming`, what stays there is new
    ChangedRows changed;
    for (int row = 0; row < count(); ++row) {
        const auto it = incoming.constFind(m_rows[size_t(row)].id);
        if (it == incoming.cend())
            continue;
        const TorrentRow& fresh = rows[it.value()];
        incoming.erase(it);
        if (m_rows[size_t(row)] == fresh)
            continue;
        m_rows[size_t(row)] = fresh;
        changed.add(row);
    }
    changed.flush([this](int first, int last) { emit dataChanged(index(first, 0), index(last, ColCount - 1)); });

    // New ones at the end, in their order
    QList<qsizetype> arrivals;
    for (qsizetype i = 0; i < rows.size(); ++i)
        if (!rows[i].id.isEmpty() && incoming.value(rows[i].id, -1) == i)
            arrivals.append(i);
    if (arrivals.isEmpty())
        return;
    beginInsertRows({}, count(), count() + int(arrivals.size()) - 1);
    for (const qsizetype i : std::as_const(arrivals)) {
        m_rows.push_back(rows[i]);
        m_keys.push_back(m_nextKey++);
    }
    endInsertRows();
}

void TorrentListModel::upsertRow(const TorrentRow& row)
{
    if (row.id.isEmpty())
        return;
    const int at = rowOf(row.id);
    if (at >= 0) {
        if (m_rows[size_t(at)] == row)
            return;
        m_rows[size_t(at)] = row;
        emit dataChanged(index(at, 0), index(at, ColCount - 1));
        return;
    }
    const int first = count();
    beginInsertRows({}, first, first);
    m_rows.push_back(row);
    m_keys.push_back(m_nextKey++);
    endInsertRows();
}

void TorrentListModel::removeRow(const QString& id)
{
    const int at = rowOf(id);
    if (at < 0)
        return;
    beginRemoveRows({}, at, at);
    m_files.remove(m_keys[size_t(at)]);
    m_rows.erase(m_rows.begin() + at);
    m_keys.erase(m_keys.begin() + at);
    endRemoveRows();
}

void TorrentListModel::clear()
{
    if (m_rows.empty())
        return;
    beginResetModel();
    m_rows.clear();
    m_keys.clear();
    m_files.clear();
    endResetModel();
}

const TorrentRow* TorrentListModel::findById(const QString& id) const
{
    return rowAt(rowOf(id));
}

const TorrentRow* TorrentListModel::rowAt(int row) const
{
    if (row < 0 || row >= count())
        return nullptr;
    return &m_rows[size_t(row)];
}

QString TorrentListModel::idAt(int row) const
{
    const TorrentRow* r = rowAt(row);
    return r ? r->id : QString();
}

int TorrentListModel::rowOf(const QString& id) const
{
    const auto it = std::ranges::find(m_rows, id, &TorrentRow::id);
    return it == m_rows.end() ? -1 : int(it - m_rows.begin());
}

QString TorrentListModel::idOf(const QModelIndex& index) const
{
    if (!index.isValid())
        return {};
    return index.internalId() == 0 ? idAt(index.row()) : idAt(rowOfKey(keyOf(index)));
}

const TorrentFileRow* TorrentListModel::fileAt(const QModelIndex& index) const
{
    const int node = nodeOf(index);
    if (node < 0)
        return nullptr;
    const FileSet* set = fileSetOf(index);
    const int item = set->tree.nodes.at(node).item;
    return item < 0 ? nullptr : &set->files[size_t(item)];
}

QList<int> TorrentListModel::filesUnder(const QModelIndex& index) const
{
    QList<int> out;
    const int top = nodeOf(index);
    if (top < 0)
        return out;
    const FileSet* set = fileSetOf(index);
    QList<int> todo{top};
    while (!todo.isEmpty()) {
        const PathTree::Node& n = set->tree.nodes.at(todo.takeLast());
        if (n.item >= 0)
            out.append(set->files[size_t(n.item)].index);
        todo.append(n.children);
    }
    return out;
}

QString TorrentListModel::folderOf(const QModelIndex& index) const
{
    if (const TorrentFileRow* file = fileAt(index))
        return file->path.left(std::max<qsizetype>(0, file->path.lastIndexOf(u'/')));
    const int node = nodeOf(index);
    if (node < 0)
        return {};
    // the tree leaves the common root out
    const FileSet* set = fileSetOf(index);
    QStringList paths;
    paths.reserve(qsizetype(set->files.size()));
    for (const TorrentFileRow& f : set->files)
        paths.append(f.path);
    return paths.value(0).left(commonRootLength(paths)) + set->tree.nodes.at(node).path;
}

bool TorrentListModel::hasFiles(const QString& id) const
{
    const int row = rowOf(id);
    return row >= 0 && m_files.contains(m_keys[size_t(row)]);
}

void TorrentListModel::setFiles(const QString& id, const QCborArray& files)
{
    const int row = rowOf(id);
    if (row < 0)
        return;
    FileSet set;
    int maxIndex = -1;
    for (const auto& v : files)
        maxIndex = std::max(maxIndex, int(v.toMap().value(QStringLiteral("index")).toInteger()));
    set.priorities = QList<int>(maxIndex + 1, 4);
    for (const auto& v : files) {
        const QCborMap m = v.toMap();
        TorrentFileRow f;
        f.index = int(m.value(QStringLiteral("index")).toInteger(-1));
        f.priority = int(m.value(QStringLiteral("priority")).toInteger(4));
        if (f.index >= 0 && f.index < set.priorities.size())
            set.priorities[f.index] = f.priority;
        if (m.value(QStringLiteral("pad")).toBool())
            continue;   // alignment padding, not a real file
        f.path = m.value(QStringLiteral("path")).toString();
        f.size = m.value(QStringLiteral("size")).toInteger();
        f.done = m.value(QStringLiteral("done")).toInteger();
        f.lacking = m.value(QStringLiteral("lacking")).toBool();
        set.files.push_back(std::move(f));
    }

    const quintptr key = m_keys[size_t(row)];
    const QModelIndex parent = index(row, 0);
    auto it = m_files.find(key);
    if (it != m_files.end() && std::ranges::equal(it->files, set.files, {}, &TorrentFileRow::path, &TorrentFileRow::path)) {
        // same file list: update in place, selection and open folders stay
        set.tree = it->tree;
        set.sumFolders();
        const FileSet old = std::exchange(*it, std::move(set));
        const PathTree& tree = it->tree;
        const auto differs = [&](int node) {
            const int item = tree.nodes.at(node).item;
            return item >= 0 ? old.files[size_t(item)] != it->files[size_t(item)]
                             : old.sums[size_t(node)] != it->sums[size_t(node)];
        };
        for (int folder = -1; folder < tree.nodes.size(); ++folder) {
            const QList<int>& kids = tree.childrenOf(folder);
            ChangedRows changed;
            for (int i = 0; i < kids.size(); ++i)
                if (differs(kids.at(i)))
                    changed.add(i);
            changed.flush([&](int first, int last) {
                const quintptr child = childId(key, folder);
                emit dataChanged(createIndex(first, 0, child), createIndex(last, ColCount - 1, child));
            });
        }
        return;
    }
    if (const int oldCount = rowCount(parent); oldCount > 0) {
        beginRemoveRows(parent, 0, oldCount - 1);
        *it = {};
        endRemoveRows();
    }
    QStringList paths;
    paths.reserve(qsizetype(set.files.size()));
    for (const TorrentFileRow& f : set.files)
        paths.append(f.path);
    set.tree = PathTree::build(paths);
    set.sumFolders();
    if (const int newCount = int(set.tree.roots.size()); newCount > 0) {
        beginInsertRows(parent, 0, newCount - 1);
        m_files.insert(key, std::move(set));
        endInsertRows();
    } else {
        m_files.insert(key, std::move(set));
    }
}

QList<int> TorrentListModel::priorities(const QString& id) const
{
    const int row = rowOf(id);
    if (row < 0)
        return {};
    return m_files.value(m_keys[size_t(row)]).priorities;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

QVariant TorrentListModel::displayData(const TorrentRow& r, int column) const
{
    switch (column) {
    case ColName:      return r.name;
    case ColSize:      return r.hasMetadata ? formatByteSize(r.size) : QStringLiteral("?");
    case ColDone:      return formatByteSize(r.done);
    case ColProgress:  return QStringLiteral("%1%").arg(formatPercent(r.progress * 100.0));
    case ColStatus:    return statusText(r);
    case ColDownSpeed: return r.rateDown > 0 ? formatByteRate(r.rateDown) : QString();
    case ColUpSpeed:   return r.rateUp > 0 ? formatByteRate(r.rateUp) : QString();
    case ColSeeds:     return countWithTotal(r.seeds, r.seedsTotal);
    case ColPeers:     return countWithTotal(r.peers, r.peersTotal);
    case ColRatio: {
        const double ratio = r.ratio();
        if (ratio == kShareRatioInfinite)
            return QStringLiteral("∞");
        return ratio < 0 ? QStringLiteral("—") : QLocale().toString(ratio, 'f', 2);
    }
    case ColEta:
        // "ETA (bytes)" as Transfers; "?" without speed or while paused
        if (r.isComplete() || !r.hasMetadata)
            return QString();
        return formatRemaining(r.state == TorrentState::Paused ? -1 : r.eta, r.size - r.done);
    case ColAdded:
        return r.addedAt > 0
                   ? toDisplayString(QDateTime::fromSecsSinceEpoch(r.addedAt))
                   : QString();
    case ColUploaded:        return formatByteSize(r.uploaded);
    case ColSessionUploaded: return formatByteSize(r.sessionUploaded);
    case ColDownloaded:      return formatByteSize(r.downloaded);
    case ColCategory:
        // blank, not "All": 0 is no category; an index the list no longer has shows as a number
        if (r.category <= 0)
            return QString();
        return r.category < m_categoryNames.size() ? m_categoryNames.at(r.category) : QString::number(r.category);
    case ColTracker:         return r.tracker;
    default:
        return {};
    }
}

QVariant TorrentListModel::sortData(const TorrentRow& r, int column) const
{
    // Raw values, not the formatted strings ("9.90 MB" > "10.00 GB" as text)
    switch (column) {
    case ColName:      return r.name;
    case ColSize:      return QVariant::fromValue(r.size);
    case ColDone:      return QVariant::fromValue(r.done);
    case ColProgress:  return r.progress;
    case ColStatus:    // "Waiting" right after "Downloading"
        return stateRank(r.state) * 2 + (r.state == TorrentState::Downloading && r.rateDown <= 0 ? 1 : 0);
    case ColDownSpeed: return QVariant::fromValue(r.rateDown);
    case ColUpSpeed:   return QVariant::fromValue(r.rateUp);
    case ColSeeds:     return r.seeds;
    case ColPeers:     return r.peers;
    case ColRatio: {
        const double ratio = r.ratio();
        return ratio == kShareRatioInfinite ? 1e12 : ratio;
    }
    case ColEta:
        // unknown sorts after every known time
        return QVariant::fromValue(r.eta < 0 || r.isComplete() || r.state == TorrentState::Paused ? std::numeric_limits<qint64>::max()
                                                               : r.eta);
    case ColAdded:     return QVariant::fromValue(r.addedAt);
    case ColUploaded:        return QVariant::fromValue(r.uploaded);
    case ColSessionUploaded: return QVariant::fromValue(r.sessionUploaded);
    case ColDownloaded:      return QVariant::fromValue(r.downloaded);
    case ColNetworks:        return transferNetsText(torrentNetworks(r));
    case ColCategory:        return r.category;   // the user's tab order, as Transfers
    case ColTracker:         return r.tracker;
    default:           return {};
    }
}

QVariant TorrentListModel::barData(const TorrentRow& r, int role) const
{
    switch (role) {
    case kTorrentBarRole:         return r.pieceMap;
    case kTorrentBarPercentRole:  return r.progress * 100.0;
    case kTorrentBarPausedRole:   return r.state == TorrentState::Paused
                                         || r.state == TorrentState::Error;
    case kTorrentBarCompleteRole: return r.isComplete();
    case kTorrentBarSourcesRole:  return r.peers + r.seeds;
    case kTorrentBarLackRole:     return r.lackMap;
    case kTorrentBarMoveRole:
        if (r.state != TorrentState::Moving)
            return {};
        return r.moveProgress >= 0 ? r.moveProgress * 100.0 : -1.0;
    default:                      return {};
    }
}

void TorrentListModel::FileSet::sumFolders()
{
    sums.assign(size_t(tree.nodes.size()), {});
    QList<bool> seen(tree.nodes.size(), false);
    // bottom up: a parent's node always comes before its children's
    for (qsizetype i = tree.nodes.size() - 1; i >= 0; --i) {
        const PathTree::Node& n = tree.nodes.at(i);
        if (n.parent < 0)
            continue;
        FolderSum own = sums[size_t(i)];
        if (n.item >= 0) {
            const TorrentFileRow& f = files[size_t(n.item)];
            own = {f.size, std::clamp<qint64>(f.done, 0, std::max<qint64>(f.size, 0)), f.priority,
                   f.lacking && f.priority > 0};
        }
        FolderSum& up = sums[size_t(n.parent)];
        up.size += own.size;
        up.done += own.done;
        up.lacking = up.lacking || own.lacking;
        up.priority = !seen.at(n.parent) || up.priority == own.priority ? own.priority : -1;
        seen[n.parent] = true;
    }
}

const TorrentListModel::FileSet* TorrentListModel::fileSetOf(const QModelIndex& index) const
{
    if (!index.isValid())
        return nullptr;
    quintptr key = 0;
    if (index.internalId() != 0)
        key = keyOf(index);
    else if (index.row() < count())
        key = m_keys[size_t(index.row())];
    const auto it = m_files.constFind(key);
    return it == m_files.cend() ? nullptr : &it.value();
}

int TorrentListModel::nodeOf(const QModelIndex& child) const
{
    if (!child.isValid() || child.internalId() == 0)
        return -1;
    const FileSet* set = fileSetOf(child);
    const int folder = parentNodeOf(child);
    if (!set || folder >= set->tree.nodes.size())
        return -1;
    return set->tree.childrenOf(folder).value(child.row(), -1);
}

int TorrentListModel::rowOfKey(quintptr key) const
{
    const auto it = std::ranges::find(m_keys, key);
    return it == m_keys.end() ? -1 : int(it - m_keys.begin());
}

const TorrentRow* TorrentListModel::parentRowOf(const QModelIndex& child) const
{
    return rowAt(rowOfKey(keyOf(child)));
}

QVariant TorrentListModel::fileData(const TorrentRow& r, const TorrentFileRow& f, int column,
                                    int role) const
{
    const qsizetype slash = f.path.lastIndexOf(QLatin1Char('/'));
    const QString name = slash >= 0 ? f.path.mid(slash + 1) : f.path;
    // #310: older cores sent done > size
    const double share = f.size > 0 ? std::min(double(f.done) / double(f.size), 1.0) : 1.0;
    const bool complete = f.size > 0 && f.done >= f.size;

    if (column == ColProgress) {
        switch (role) {
        case kTorrentBarRole:         return QByteArray();
        case kTorrentBarPercentRole:  return share * 100.0;
        case kTorrentBarPausedRole:   return r.state == TorrentState::Paused
                                             || r.state == TorrentState::Error || f.priority == 0;
        case kTorrentBarCompleteRole: return complete;
        case kTorrentBarSourcesRole:  return f.lacking ? 0 : r.peers + r.seeds;   // red: cannot complete now
        default: break;
        }
    }

    switch (role) {
    case Qt::DisplayRole:
        switch (column) {
        case ColName:     return name;
        case ColSize:     return formatByteSize(f.size);
        case ColDone:     return formatByteSize(f.done);
        case ColProgress: return QStringLiteral("%1%").arg(formatPercent(share * 100.0));
        case ColStatus:   return torrentFilePriorityName(f.priority);
        default:          return {};
        }
    case Qt::UserRole:
        switch (column) {
        case ColName:     return name;
        case ColSize:     return QVariant::fromValue(f.size);
        case ColDone:     return QVariant::fromValue(f.done);
        case ColProgress: return share;
        case ColStatus:   return f.priority;
        default:          return {};
        }
    case Qt::DecorationRole:
        return column == ColName ? QVariant(fileTypeIconForName(name)) : QVariant{};
    case Qt::TextAlignmentRole:
        return column == ColSize || column == ColDone
                   ? QVariant(int(Qt::AlignRight | Qt::AlignVCenter)) : QVariant{};
    case Qt::ForegroundRole:
        return f.priority == 0 ? QVariant::fromValue(QColor(0x88, 0x88, 0x88)) : QVariant{};
    case Qt::ToolTipRole:
        return column == ColName ? QVariant(f.path) : QVariant{};
    default:
        return {};
    }
}

QVariant TorrentListModel::folderData(const TorrentRow& r, const PathTree::Node& n, const FolderSum& sum,
                                      int column, int role) const
{
    if (role == Qt::DecorationRole) {
        static const QIcon folder = skinIcon(QStringLiteral(":/icons/FolderOpen.ico"));
        return column == ColName ? QVariant(folder) : QVariant{};
    }
    if (role == Qt::ToolTipRole)
        return column == ColName ? QVariant(n.path) : QVariant{};
    if (column == ColStatus && sum.priority < 0) {
        if (role == Qt::DisplayRole)
            return tr("Mixed");   // its files have different priorities
        if (role == Qt::UserRole)
            return -1;
    }
    // the rest as a file of the summed size
    TorrentFileRow f;
    f.path = n.name;
    f.size = sum.size;
    f.done = sum.done;
    f.priority = sum.priority < 0 ? 4 : sum.priority;
    f.lacking = sum.lacking;
    return fileData(r, f, column, role);
}

QString TorrentListModel::statusText(const TorrentRow& r) const
{
    const QString name = torrentStatusName(r);
    if (r.state == TorrentState::Error && !r.error.isEmpty())
        return QStringLiteral("%1 — %2").arg(name, r.error);
    if (r.state == TorrentState::Queued && r.queuePosition >= 0)
        return tr("%1 (#%2)").arg(argStr(name), argStr(r.queuePosition + 1));
    return name;
}

} // namespace eMule
