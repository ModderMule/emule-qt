#include "pch.h"
/// @file SharedFilesModel.cpp
/// @brief Table model for the Shared Files list — implementation.

#include "controls/SharedFilesModel.h"
#include "app/SkinIcons.h"

#include <QDir>
#include <QSet>

#include "controls/FilterEdit.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "utils/CompleteSourcesText.h"
#include "utils/ClientIcons.h"
#include "utils/Ed3kKeyText.h"
#include "utils/FileTypeText.h"
#include "utils/OtherFunctions.h"
#include "utils/PriorityText.h"
#include "utils/RatingIcons.h"
#include "utils/SharedDirState.h"
#include "utils/StringUtils.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QLocale>
#include <QIcon>
#include <QPainter>
#include <QPixmap>
#include "utils/DateTimeFormat.h"

namespace eMule {

namespace {

/// Priority ordinal for sorting (higher priority = higher ordinal).
int priorityOrdinal(int prio)
{
    switch (prio) {
    case 4:  return 0; // Very Low
    case 0:  return 1; // Low
    case 1:  return 2; // Normal
    case 2:  return 3; // High
    case 3:  return 4; // Very High
    default: return 2;
    }
}

/// MFC's label-tip text for the "Shared eD2K|Kad" cell (SharedFilesCtrl.cpp:649-651), plus ed3k.
QString networkText(const SharedFileRow& f)
{
    const auto yesNo = [](bool on) {
        return on ? QCoreApplication::translate("eMule::SharedFilesModel", "Yes")
                  : QCoreApplication::translate("eMule::SharedFilesModel", "No");
    };
    return QStringLiteral("%1|%2|%3").arg(yesNo(f.publishedED2K), yesNo(f.kadPublished), yesNo(f.ed3kPublished));
}

/// The cell itself: the server, Kad and ed3k icons, each at a fixed offset
/// (MFC CSharedFilesCtrl::DrawItem case 11, SharedFilesCtrl.cpp:585-595; ed3k is ours).
/// ed3k: the red globe; under the anonymous key greyed.
QVariant networkIcons(const SharedFileRow& f)
{
    const bool anon = f.ed3kPublished && f.ed3kKey == QLatin1String("Anonymous");
    const int key = (f.publishedED2K ? 1 : 0) | (f.kadPublished ? 2 : 0) | (f.ed3kPublished ? 4 : 0) | (anon ? 8 : 0);
    if (key == 0)
        return {};
    static QPixmap cache[16];
    static quint64 skinSeen = 0;
    if (SkinIcons::instance().changedSince(skinSeen))
        std::ranges::fill(cache, QPixmap());
    QPixmap& pm = cache[key];
    if (pm.isNull()) {
        pm = QPixmap(56, 16);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        if (f.publishedED2K)
            skinIcon(QStringLiteral(":/icons/FileSharedServer.ico")).paint(&p, 0, 0, 16, 16);
        if (f.kadPublished)
            skinIcon(QStringLiteral(":/icons/FileSharedKad.ico")).paint(&p, 20, 0, 16, 16);
        if (f.ed3kPublished)
            ed3kNetworkIcon(anon).paint(&p, 40, 0, 16, 16);
    }
    return pm;
}

/// The same as names, "eD2K, Kad, ed3k" (Display > "Show network names instead of icons").
QString networkNames(const SharedFileRow& f)
{
    QList<TransferNet> nets;
    if (f.publishedED2K)
        nets << TransferNet::Ed2k;
    if (f.kadPublished)
        nets << TransferNet::Kad;
    if (f.ed3kPublished)
        nets << (f.ed3kKey == QLatin1String("Anonymous") ? TransferNet::Ed3kAnon : TransferNet::Ed3k);
    return transferNetsText(nets);
}

/// Media length as MFC SecToTimeLength: m:ss or h:mm:ss.
QString lengthText(int64_t seconds)
{
    if (seconds <= 0)
        return {};
    if (seconds < 3600)
        return QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2:%3")
        .arg(seconds / 3600)
        .arg((seconds % 3600) / 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// SharedFileRow
// ---------------------------------------------------------------------------

QString SharedFileRow::filePath() const
{
    switch (m_pathKind) {
    case PathKind::Joined: return joinedPath();
    case PathKind::Own:    return rare->ownPath;
    case PathKind::None:   break;
    }
    return {};
}

void SharedFileRow::setFilePath(const QString& full)
{
    m_pathKind = full.isEmpty() ? PathKind::None : full == joinedPath() ? PathKind::Joined : PathKind::Own;
    if (m_pathKind == PathKind::Own || !rare->ownPath.isEmpty())
        rare.edit().ownPath = m_pathKind == PathKind::Own ? full : QString();
}

QString SharedFileRow::ed2kLink() const
{
    if (m_linkKind == LinkKind::None)
        return {};
    ED2KFileLink link;
    link.name = fileName;
    link.size = static_cast<uint64>(fileSize);
    link.hash = hash.bytes();
    if (m_linkKind == LinkKind::WithAich) {
        link.aichHash = AICHHash(m_aich.data());
        link.hasValidAICHHash = true;
    }
    return link.toLink({.aichHash = true});   // AbstractFile::getED2kLink()'s basic one
}

void SharedFileRow::setEd2kLink(const QString& link)
{
    m_linkKind = link.isEmpty() ? LinkKind::None : LinkKind::Plain;
    m_aich = {};
    // a '|' in the name is escaped: the last "|h=" is the hash
    const QLatin1StringView tag("|h=");
    const qsizetype at = link.lastIndexOf(tag);
    if (at < 0)
        return;
    const qsizetype from = at + tag.size();
    const qsizetype to = link.indexOf(u'|', from);
    if (to > from && decodeBase32(link.sliced(from, to - from), m_aich.data(), m_aich.size()) == m_aich.size())
        m_linkKind = LinkKind::WithAich;
}

QString SharedFileRow::joinedPath() const
{
    return path.endsWith(u'/') ? QString(path + fileName) : QString(path + u'/' + fileName);
}

// ---------------------------------------------------------------------------
// SharedFilesModel
// ---------------------------------------------------------------------------

SharedFilesModel::SharedFilesModel(QObject* parent)
    : AbstractTableModel<SharedFileRow>(parent)
{
}

QVariant SharedFilesModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= static_cast<int>(m_rows.size()))
        return {};

    const auto& f = m_rows[static_cast<size_t>(index.row())];

    // MFC's LVCFMT_RIGHT columns (SharedFilesCtrl.cpp:265-280)
    if (role == Qt::TextAlignmentRole) {
        switch (index.column()) {
        case ColSize: case ColRequests: case ColAccepted: case ColTransferred:
        case ColCompleteSources: case ColLength: case ColBitrate:
        case ColRatio: case ColSessionRatio:
        case ColCompleteEstimate: case ColLocalComplete: case ColServerComplete:
        case ColKadSources: case ColEd3kSources:
            return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
        default:
            return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
        }
    }

    // Type icon plus eMule's comment/rating mark, as MFC's shared list draws them
    // (srchybrid/SharedFilesCtrl.cpp:561-568), plus the port's own fake-file mark,
    // the same one the download list draws. Nothing here touches the disk: the
    // daemon's background sweep settled the verdict and sent a bool.
    if (role == Qt::DecorationRole && index.column() == ColFileName) {
        // #212: torrent mark right after the type icon: a torrent has this file
        return fileMarksIcon(f.fileType, f.fileName, containerMark(f.containerSuspect, f.containerMislabelled),
                             f.ownComment,
                             ratingMark(f.hasComment, f.userRating),
                             f.rare->torrents.isEmpty() ? QString() : QStringLiteral(":/icons/Torrent.ico"));
    }
    if (role == Qt::DecorationRole && index.column() == ColSharedNetworks)
        return thePrefs.showNetworkNames() ? QVariant() : networkIcons(f);

    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case ColFileName:
            return f.fileName;
        case ColSize:
            return formatByteSize(f.fileSize);
        case ColType:
            return fileTypeText(f.fileType, f.fileName);
        case ColPriority:
            // "PS" in front, as MorphXT: behind, the column would cut it off
            return f.powerShared ? QStringLiteral("PS ") + uploadPriorityText(f.upPriority, f.isAutoUpPriority)
                                 : uploadPriorityText(f.upPriority, f.isAutoUpPriority);
        case ColRequests:
            return QStringLiteral("%1 (%2)").arg(f.requests).arg(f.allTimeRequests);
        case ColTransferred:
            return QStringLiteral("%1 (%2)")
                .arg(formatByteSize(f.transferred), formatByteSize(f.allTimeTransferred));
        case ColSharedParts: {
            if (f.fileSize <= 0) return QStringLiteral("0%");
            const double pct = 100.0 * static_cast<double>(f.completedSize) / static_cast<double>(f.fileSize);
            return QStringLiteral("%1%").arg(pct, 0, 'f', 0);
        }
        case ColCompleteSources:
            return completeSourcesText(f.completeSourcesLo, f.completeSourcesHi, false);
        case ColSharedNetworks:
            return thePrefs.showNetworkNames() ? networkNames(f) : QString();   // else icons
        case ColFolder:
            return f.path;
        case ColFileId:
            return f.fileId().toUpper();
        case ColAccepted:
            return QStringLiteral("%1 (%2)").arg(f.acceptedUploads).arg(f.allTimeAccepted);
        case ColArtist:  return f.rare->artist;
        case ColAlbum:   return f.rare->album;
        case ColTitle:   return f.rare->title;
        case ColLength:  return lengthText(f.length);
        case ColBitrate:
            return f.bitrate > 0 ? tr("%1 Kbit/s").arg(f.bitrate) : QString();
        case ColCodec:   return f.codec;
        case ColRatio:        return formatShareRatio(f.allTimeTransferred, f.fileSize);
        case ColSessionRatio: return formatShareRatio(f.transferred, f.fileSize);
        case ColLastRequest:
            return f.lastRequested > 0
                ? toDisplayString(QDateTime::fromSecsSinceEpoch(f.lastRequested))
                : QString();
        case ColEd3kKey:
            return ed3kKeyText(f.ed3kKey);
        case ColCompleteEstimate: case ColLocalComplete: case ColServerComplete:
        case ColKadSources: case ColEd3kSources:
            return f.sources.text(sourceColumn(index.column()));
        case ColCategory:
            return categoryText(f.category);
        default: break;
        }
    }

    if (role == Qt::ToolTipRole) {
        if (const QString tip = f.sources.tip(sourceColumn(index.column())); !tip.isEmpty())
            return tip;
        const QString tip = tr(
            "File Name:\t%1\n"
            "ED2K Hash:\t%2\n"
            "Type:\t%3\n"
            "Priority:\t%4\n"
            "Requests:\t%5 (%6)\n"
            "Accepted:\t%7 (%8)\n"
            "Transferred:\t%9 (%10)\n"
            "Complete Sources:\t%11\n"
            "Shared eD2K|Kad|ed3k:\t%12\n"
            "Folder:\t%13")
            .arg(argStr(f.fileName), argStr(f.ed3kOnly ? QStringLiteral("-") : f.hash.toString()), argStr(fileTypeText(f.fileType, f.fileName)),
                 argStr(uploadPriorityText(f.upPriority, f.isAutoUpPriority)),
                 argStr(f.requests), argStr(f.allTimeRequests),
                 argStr(f.acceptedUploads), argStr(f.allTimeAccepted),
                 argStr(formatByteSize(f.transferred)), argStr(formatByteSize(f.allTimeTransferred)),
                 argStr(completeSourcesText(f.completeSourcesLo, f.completeSourcesHi, false)),
                 argStr(networkText(f)), argStr(f.path));
        // The marks in column 0 explain themselves here, worded exactly as they are
        // in the download list — same helper, same cell, same sentence.
        QString torrents;
        for (const auto& [id, name] : f.rare->torrents)
            torrents += u'\n' + tr("Torrent:\t%1").arg(name);
        // PowerShare's lookups, only what answered
        QString power;
        if (f.powerShared)
            power += u'\n' + tr("PowerShare:\tOn");
        if (f.sources.serverSources >= 0)
            power += u'\n' + tr("Complete on the server:\t%1 of %2").arg(f.sources.serverComplete).arg(f.sources.serverSources);
        if (f.sources.kadSources >= 0)
            power += u'\n' + tr("Sources in Kad:\t%1").arg(f.sources.kadSources);
        if (f.sources.ed3kSources >= 0)
            power += u'\n' + tr("Sources on ed3k:\t%1").arg(f.sources.ed3kSources);
        if (f.sources.completeEstimate >= 0)
            power += u'\n' + tr("Complete Sources (PowerShare):\t%1").arg(f.sources.completeEstimate);
        return QString(tip + power + torrents
                       + fileMarksTooltip(f.fileName, containerMark(f.containerSuspect, f.containerMislabelled),
                                          f.rare->containerActual, f.hasComment, f.userRating));
    }

    if (role == AltSortRole) {
        switch (index.column()) {
        case ColRequests:       return QVariant::fromValue(f.requests);
        case ColAccepted:       return QVariant::fromValue(f.acceptedUploads);
        case ColTransferred:    return QVariant::fromValue(f.transferred);
        case ColSharedNetworks: return (f.kadPublished ? 4 : 0) + (f.publishedED2K ? 2 : 0) + (f.ed3kPublished ? 1 : 0);
        default:                return {};
        }
    }

    // Raw data for sorting
    if (role == Qt::UserRole) {
        switch (index.column()) {
        case ColFileName:        return f.fileName.toLower();
        case ColSize:            return QVariant::fromValue(f.fileSize);
        case ColType:            return fileTypeText(f.fileType, f.fileName);
        case ColPriority:        return priorityOrdinal(f.upPriority);
        case ColRequests:        return QVariant::fromValue(f.allTimeRequests);
        case ColTransferred:     return QVariant::fromValue(f.allTimeTransferred);
        case ColSharedParts: {
            if (f.fileSize <= 0) return 0.0;
            return 100.0 * static_cast<double>(f.completedSize) / static_cast<double>(f.fileSize);
        }
        case ColCompleteSources: return f.completeSources;
        // eD2K first, Kad as the second key (SharedFilesCtrl.cpp:1208-1210, :1239-1245)
        case ColSharedNetworks:  return (f.publishedED2K ? 4 : 0) + (f.kadPublished ? 2 : 0) + (f.ed3kPublished ? 1 : 0);
        case ColFolder:          return f.path;
        case ColFileId:          return f.fileId().toLower();
        case ColAccepted:        return QVariant::fromValue(f.allTimeAccepted);
        case ColArtist:          return f.rare->artist;
        case ColAlbum:           return f.rare->album;
        case ColTitle:           return f.rare->title;
        case ColLength:          return QVariant::fromValue(f.length);
        case ColBitrate:         return QVariant::fromValue(f.bitrate);
        case ColCodec:           return f.codec;
        case ColRatio:           return shareRatio(f.allTimeTransferred, f.fileSize);
        case ColSessionRatio:    return shareRatio(f.transferred, f.fileSize);
        case ColLastRequest:     return QVariant::fromValue(f.lastRequested);
        case ColEd3kKey:         return f.ed3kKey;
        case ColCompleteEstimate: case ColLocalComplete: case ColServerComplete:
        case ColKadSources: case ColEd3kSources:
            return f.sources.key(sourceColumn(index.column()));
        case ColCategory:        return categoryText(f.category);
        default: break;
        }
    }

    // MFC's "undefined at bottom" comparers (SharedFilesCtrl.cpp:1211-1228)
    if (role == UndefinedRole) {
        switch (index.column()) {
        case ColArtist:  return f.rare->artist.isEmpty();
        case ColAlbum:   return f.rare->album.isEmpty();
        case ColTitle:   return f.rare->title.isEmpty();
        case ColLength:  return f.length <= 0;
        case ColBitrate: return f.bitrate <= 0;
        case ColCodec:   return f.codec.isEmpty();
        case ColLastRequest: return f.lastRequested <= 0;
        case ColCompleteEstimate: case ColLocalComplete: case ColServerComplete:
        case ColKadSources: case ColEd3kSources:
            return f.sources.key(sourceColumn(index.column())) < 0;
        case ColCategory: return f.category == 0;
        default:         return false;
        }
    }

    if (role == SharePartMapRole && index.column() == ColSharedParts)
        return QVariant::fromValue(f.rare->sharePartMap);

    if (role == Qt::CheckStateRole && index.column() == ColFileName && m_browseMode)
        return f.shareChecked ? Qt::Checked : Qt::Unchecked;

    return {};
}

bool SharedFilesModel::setData(const QModelIndex& index, const QVariant& value, int role)
{
    if (role != Qt::CheckStateRole || index.column() != ColFileName || !m_browseMode)
        return AbstractTableModel<SharedFileRow>::setData(index, value, role);

    const SharedFileRow* f = rowAt(index.row());
    if (!f || !f->shareToggleable || f->filePath().isEmpty())
        return false;

    // Only ask. The row keeps its old state until the daemon has actually shared or
    // excluded the file and the list is refetched — a checkbox that ticks itself and
    // then silently reverts is worse than one that waits.
    emit shareToggleRequested(f->filePath(), value.toInt() == Qt::Checked);
    return true;
}

Qt::ItemFlags SharedFilesModel::flags(const QModelIndex& index) const
{
    Qt::ItemFlags f = AbstractTableModel<SharedFileRow>::flags(index);
    if (index.isValid())
        f |= Qt::ItemIsDragEnabled;   // onto a category tab
    if (!m_browseMode || index.column() != ColFileName)
        return f;

    // The checkbox is drawn for every row, but only a toggleable one accepts a click.
    // Qt has no "checked but disabled" item state, so withholding ItemIsUserCheckable
    // is how MFC's CBS_CHECKEDDISABLED / CBS_UNCHECKEDDISABLED are expressed here.
    const SharedFileRow* row = rowAt(index.row());
    if (row && row->shareToggleable)
        f |= Qt::ItemIsUserCheckable;
    return f;
}

void SharedFilesModel::setBrowseMode(bool on)
{
    if (m_browseMode == on)
        return;
    m_browseMode = on;
    // The checkbox lives in a column that is already populated, so the view needs to
    // repaint it — but the rows themselves are about to be replaced anyway.
    if (count() > 0)
        emit dataChanged(index(0, ColFileName), index(count() - 1, ColFileName),
                         {Qt::CheckStateRole});
}

QVariant SharedFilesModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation == Qt::Horizontal && role == Qt::ToolTipRole) {
        const QString help = PowerShareSources::help(sourceColumn(section));
        return help.isEmpty() ? QVariant{} : QVariant(help);
    }
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};

    switch (section) {
    case ColFileName:        return tr("File Name");
    case ColSize:            return tr("Size");
    case ColType:            return tr("Type");
    case ColPriority:        return tr("Priority");
    case ColRequests:        return tr("Requests");
    case ColTransferred:     return tr("Transferred Data");
    case ColSharedParts:     return tr("Shared parts");
    case ColCompleteSources: return tr("Complete Sources");
    case ColSharedNetworks:  return tr("Shared eD2K|Kad|ed3k");
    case ColFolder:          return tr("Folder");
    case ColFileId:          return tr("File ID");
    case ColAccepted:        return tr("Accepted Requests");
    case ColArtist:          return tr("Artist");
    case ColAlbum:           return tr("Album");
    case ColTitle:           return tr("Title");
    case ColLength:          return tr("Length");
    case ColBitrate:         return tr("Bitrate");
    case ColCodec:           return tr("Codec");
    case ColRatio:           return tr("Ratio");
    case ColSessionRatio:    return tr("Session Ratio");
    case ColLastRequest:     return tr("Last Request");
    case ColEd3kKey:         return tr("ed3k Key");
    case ColCompleteEstimate: case ColLocalComplete: case ColServerComplete:
    case ColKadSources: case ColEd3kSources:
        return PowerShareSources::title(sourceColumn(section));
    case ColCategory:        return tr("Category");
    default:                 return {};
    }
}

void SharedFilesModel::setCategoryNames(QStringList names)
{
    if (m_categoryNames == names)
        return;
    m_categoryNames = std::move(names);
    if (!m_rows.empty())
        emit dataChanged(index(0, ColCategory), index(count() - 1, ColCategory));
}

QString SharedFilesModel::hashAt(int row) const
{
    if (const SharedFileRow* r = rowAt(row))
        return r->hash;
    return {};
}

bool SharedFilesModel::containsHash(const QString& hexHash) const
{
    return rowIndex().contains(keyOf(hexHash));
}

const SharedFileRow* SharedFilesModel::findByHash(const QString& hexHash) const
{
    const auto& rowOf = rowIndex();
    const auto it = rowOf.constFind(keyOf(hexHash));
    return it != rowOf.constEnd() ? rowAt(*it) : nullptr;
}

// ---------------------------------------------------------------------------
// Updates
// ---------------------------------------------------------------------------

const QHash<Md4Id, int>& SharedFilesModel::rowIndex() const
{
    if (!m_rowOfStale)
        return m_rowOf;
    m_rowOfStale = false;
    m_rowOf.clear();
    m_rowOf.reserve(static_cast<qsizetype>(m_rows.size()));
    for (size_t i = 0; i < m_rows.size(); ++i)
        if (!m_rows[i].hash.isEmpty())
            m_rowOf.insert(m_rows[i].hash, static_cast<int>(i));
    return m_rowOf;
}

void SharedFilesModel::clear()
{
    if (!m_rows.empty())
        resetFiles({});
}

void SharedFilesModel::resetFiles(std::vector<SharedFileRow> files)
{
    beginResetModel();
    m_rows = std::move(files);
    m_rowOfStale = true;
    endResetModel();
}

bool SharedFilesModel::setFiles(std::vector<SharedFileRow> files)
{
    // Matching is by hash; without one on every row there is nothing to match by.
    const auto hasHash = [](const SharedFileRow& r) { return !r.hash.isEmpty(); };
    if (m_rows.empty() || rowIndex().size() != static_cast<qsizetype>(m_rows.size())
        || !std::ranges::all_of(files, hasHash)) {
        resetFiles(std::move(files));
        return true;
    }

    QHash<Md4Id, size_t> incoming;
    incoming.reserve(static_cast<qsizetype>(files.size()));
    for (size_t i = 0; i < files.size(); ++i)
        incoming.insert(files[i].hash, i);

    const auto leaves = [&incoming](const Md4Id& key) { return !incoming.contains(key); };
    if (const qsizetype leaving = countRows(leaves); mostLeave(leaving)) {
        resetFiles(std::move(files));
        return true;
    } else {
        dropRows(leaves, leaving);
    }

    // Survivors, in place; only the rows that differ are announced.
    std::vector<bool> used(files.size(), false);
    ChangedRows changed;
    for (size_t r = 0; r < m_rows.size(); ++r) {
        const size_t src = incoming.value(m_rows[r].hash);
        used[src] = true;
        if (m_rows[r] == files[src])
            continue;
        m_rows[r] = std::move(files[src]);
        changed.add(static_cast<int>(r));
    }
    changed.flush([this](int first, int last) { emit dataChanged(index(first, 0), index(last, ColCount - 1)); });

    // Arrivals, in one batch at the end.
    const auto arrivals = static_cast<int>(std::ranges::count(used, false));
    if (arrivals > 0) {
        const int first = static_cast<int>(m_rows.size());
        beginInsertRows({}, first, first + arrivals - 1);
        for (size_t i = 0; i < files.size(); ++i)
            if (!used[i])
                m_rows.push_back(std::move(files[i]));
        m_rowOfStale = true;
        endInsertRows();
    }
    return false;
}

void SharedFilesModel::upsertFiles(std::vector<SharedFileRow> files)
{
    std::vector<SharedFileRow> arrivals;
    QHash<Md4Id, size_t> arrivalOf;
    ChangedRows changed;
    const auto& rowOf = rowIndex();
    for (SharedFileRow& file : files) {
        if (file.hash.isEmpty())
            continue;
        const auto it = rowOf.constFind(file.hash);
        if (it == rowOf.constEnd()) {
            // the same file twice in one batch: the later row wins
            const Md4Id key = file.hash;
            if (const auto dup = arrivalOf.constFind(key); dup != arrivalOf.constEnd()) {
                arrivals[*dup] = std::move(file);
            } else {
                arrivalOf.insert(key, arrivals.size());
                arrivals.push_back(std::move(file));
            }
            continue;
        }
        const int row = *it;
        if (m_rows[static_cast<size_t>(row)] == file)
            continue;
        m_rows[static_cast<size_t>(row)] = std::move(file);
        changed.add(row);
    }
    changed.flush([this](int first, int last) { emit dataChanged(index(first, 0), index(last, ColCount - 1)); });
    if (arrivals.empty())
        return;

    const int first = static_cast<int>(m_rows.size());
    beginInsertRows({}, first, first + static_cast<int>(arrivals.size()) - 1);
    for (SharedFileRow& file : arrivals) {
        m_rowOf.insert(file.hash, static_cast<int>(m_rows.size()));
        m_rows.push_back(std::move(file));
    }
    endInsertRows();
}

SharedFilesModel::Removal SharedFilesModel::removeFiles(const QStringList& hexHashes)
{
    QSet<Md4Id> gone;
    const auto& rowOf = rowIndex();
    for (const QString& hash : hexHashes)
        if (const Md4Id key = keyOf(hash); rowOf.contains(key))
            gone.insert(key);
    if (gone.isEmpty())
        return Removal::None;

    const auto leaves = [&gone](const Md4Id& key) { return gone.contains(key); };
    if (mostLeave(gone.size())) {
        // in place: was a copy of every row first
        beginResetModel();
        std::erase_if(m_rows, [&leaves](const SharedFileRow& r) { return leaves(r.hash); });
        m_rowOfStale = true;
        endResetModel();
        return Removal::Reset;
    }
    dropRows(leaves, gone.size());
    return Removal::Rows;
}

qsizetype SharedFilesModel::countRows(const std::function<bool(const Md4Id&)>& leaves) const
{
    return std::ranges::count_if(m_rows, [&leaves](const SharedFileRow& r) { return leaves(r.hash); });
}

void SharedFilesModel::dropRows(const std::function<bool(const Md4Id&)>& leaves, qsizetype leaving)
{
    // Bottom-up and a run at a time
    const auto leavesAt = [&](int row) { return leaves(m_rows[static_cast<size_t>(row)].hash); };
    for (int last = static_cast<int>(m_rows.size()) - 1; last >= 0 && leaving > 0; --last) {
        if (!leavesAt(last))
            continue;
        int first = last;
        while (first > 0 && leavesAt(first - 1))
            --first;
        beginRemoveRows({}, first, last);
        m_rows.erase(m_rows.begin() + first, m_rows.begin() + last + 1);
        m_rowOfStale = true;   // before the signal: its slots look rows up
        endRemoveRows();
        leaving -= last - first + 1;
        last = first;
    }
}

// ---------------------------------------------------------------------------
// SharedFilesSortProxy
// ---------------------------------------------------------------------------

namespace {

/// MFC EqualPaths: a trailing separator and letter case don't count
bool sameDir(const QString& a, const QString& b)
{
    if (a.isEmpty() || b.isEmpty())
        return false;
    return SharedDirState::cleanDir(a).compare(SharedDirState::cleanDir(b), Qt::CaseInsensitive) == 0;
}

/// @p dir is @p root or a folder below it
bool atOrBelow(const QString& dir, const QString& root)
{
    if (dir.isEmpty() || root.isEmpty())
        return false;
    const QString d = SharedDirState::cleanDir(dir);
    const QString r = SharedDirState::cleanDir(root);
    return d.compare(r, Qt::CaseInsensitive) == 0
        || (d.startsWith(r, Qt::CaseInsensitive) && d.size() > r.size() && d.at(r.size()) == u'/');
}

} // namespace

void SharedFilesSortProxy::setFolderFilter(SharedFilterType type, const QString& path, bool withSubdirs)
{
    if (m_filterType == type && m_filterPath == path && m_withSubdirs == withSubdirs)
        return;
    beginFilterChange();
    m_filterType = type;
    m_filterPath = path;
    m_withSubdirs = withSubdirs;
    m_dirMatches.clear();
    endFilterChange();
}

void SharedFilesSortProxy::setTextFilter(const QStringList& tokens, int column)
{
    if (m_tokens == tokens && m_tokenColumn == column)
        return;
    beginFilterChange();
    m_tokens = tokens;
    m_tokenColumn = column;
    endFilterChange();
}

void SharedFilesSortProxy::setCategoryFilter(int category)
{
    if (category == m_category)
        return;
    beginFilterChange();
    m_category = category;
    endFilterChange();
}

int SharedFilesSortProxy::rowsInCategory(int category) const
{
    const auto* model = qobject_cast<const SharedFilesModel*>(sourceModel());
    if (!model || category == 0)
        return model ? model->fileCount() : 0;
    int rows = 0;
    for (int i = 0; i < model->fileCount(); ++i)
        rows += model->fileAt(i)->category == category ? 1 : 0;
    return rows;
}

void SharedFilesSortProxy::setNetworkFilter(NetworkFilter filter)
{
    if (filter == m_network)
        return;
    beginFilterChange();
    m_network = filter;
    endFilterChange();
}

QString SharedFilesSortProxy::networkFilterName(NetworkFilter filter)
{
    switch (filter) {
    case TorrentFiles: return tr("Torrent");
    case Ed2kFiles:    return tr("eD2K + ed3k");
    case UsenetFiles:  return tr("Usenet");
    case HosterFiles:  return tr("Hoster");
    case AllNetworks:
    case NetworkFilterCount:
        break;
    }
    return tr("All");
}

bool SharedFilesSortProxy::matchesNetwork(const SharedFileRow& row, NetworkFilter filter)
{
    switch (filter) {
    case TorrentFiles: return row.fromTorrent;
    case UsenetFiles:  return row.fromUsenet;
    case HosterFiles:  return row.fromHoster;
    case Ed2kFiles:    // a browsed folder's unshared files are on no network
        return row.shareChecked && !row.fromTorrent && !row.fromUsenet && !row.fromHoster;
    case AllNetworks:
    case NetworkFilterCount:
        break;
    }
    return true;
}

std::array<int, SharedFilesSortProxy::NetworkFilterCount> SharedFilesSortProxy::networkCounts() const
{
    std::array<int, NetworkFilterCount> counts{};
    const auto* model = qobject_cast<const SharedFilesModel*>(sourceModel());
    if (!model)
        return counts;
    for (int i = 0; i < model->fileCount(); ++i) {
        if (!acceptsFolderAndText(*model, i))
            continue;
        for (int f = 0; f < NetworkFilterCount; ++f)
            if (matchesNetwork(*model->fileAt(i), static_cast<NetworkFilter>(f)))
                ++counts[static_cast<std::size_t>(f)];
    }
    return counts;
}

bool SharedFilesSortProxy::filterAcceptsRow(int sourceRow, const QModelIndex& /*sourceParent*/) const
{
    const auto* model = qobject_cast<const SharedFilesModel*>(sourceModel());
    if (!model)
        return true;
    const auto* f = model->fileAt(sourceRow);
    return f && matchesNetwork(*f, m_network) && acceptsFolderAndText(*model, sourceRow);
}

SharedCategoryNodes sharedCategoryNodes(const QList<std::pair<QString, QString>>& categories,
                                        const QString& mainIncomingDir)
{
    SharedCategoryNodes nodes;
    if (categories.size() <= 1)
        return nodes;

    const auto key = [](const QString& dir) { return SharedDirState::dirKey(dir); };
    const QString mainKey = key(mainIncomingDir);
    QSet<QString> seen;
    for (int i = 0; i < categories.size(); ++i) {
        nodes.incomplete.append({i, categories.at(i).first});
        const QString& dir = categories.at(i).second;
        if (dir.isEmpty() || key(dir) == mainKey || seen.contains(key(dir)))
            continue;
        seen.insert(key(dir));
        nodes.incomingDirs << SharedDirState::cleanDir(dir);
    }
    return nodes;
}

void SharedFilesSortProxy::setAltSort(int column, bool alt)
{
    if (alt == m_altSortColumns.contains(column))
        return;
    if (alt)
        m_altSortColumns.insert(column);
    else
        m_altSortColumns.remove(column);
    invalidate();
}

bool SharedFilesSortProxy::lessThan(const QModelIndex& left, const QModelIndex& right) const
{
    // Rows without a value stay last whichever way the column is sorted
    const bool lu = sourceModel()->data(left, SharedFilesModel::UndefinedRole).toBool();
    const bool ru = sourceModel()->data(right, SharedFilesModel::UndefinedRole).toBool();
    if (lu != ru)
        return (sortOrder() == Qt::AscendingOrder) == ru;

    const int role = m_altSortColumns.contains(left.column()) ? SharedFilesModel::AltSortRole
                                                              : static_cast<int>(Qt::UserRole);
    const QVariant lv = sourceModel()->data(left, role);
    const QVariant rv = sourceModel()->data(right, role);

    // Compare by type: string, double, else integer. Never test for LongLong:
    // int64_t is Long on Linux, and a size then sorted by its digits.
    if (lv.typeId() == QMetaType::QString || rv.typeId() == QMetaType::QString)
        return lv.toString().compare(rv.toString(), Qt::CaseInsensitive) < 0;
    if (lv.typeId() == QMetaType::Double || lv.typeId() == QMetaType::Float)
        return lv.toDouble() < rv.toDouble();
    return lv.toLongLong() < rv.toLongLong();
}

QString SharedFilesModel::categoryText(int category) const
{
    if (category <= 0)
        return {};
    return category < m_categoryNames.size() ? m_categoryNames.at(category) : tr("Cat %1").arg(category);
}

bool SharedFilesSortProxy::acceptsFolderAndText(const SharedFilesModel& model, int sourceRow) const
{
    const auto* f = model.fileAt(sourceRow);
    if (!f || (m_category > 0 && f->category != m_category))
        return false;

    // The cell's text, as MFC matches GetItemDisplayText
    if (!m_tokens.isEmpty()
        && !FilterEdit::matches(m_tokens, model.index(sourceRow, m_tokenColumn).data().toString()))
        return false;

    switch (m_filterType) {
    case SharedFilterType::AllShared:
        return true;
    // MFC CSharedFilesCtrl::AddFile (SharedFilesCtrl.cpp:386-398): "Incoming" is the
    // main incoming dir only, "Shared Directories" every finished file outside it,
    // category incoming dirs included. m_filterPath holds the main incoming dir.
    case SharedFilterType::Incoming:
        return !f->isPartFile && dirMatches(f->path);
    case SharedFilterType::Incomplete:
        return f->isPartFile;
    case SharedFilterType::SharedDirs:
        return !f->isPartFile && !dirMatches(f->path);
    case SharedFilterType::SpecificDir:
        return sameDir(f->path, m_filterPath);
    case SharedFilterType::IncompleteCategory:
        return f->isPartFile && f->category == m_filterPath.toInt();
    }
    return true;
}

bool SharedFilesSortProxy::dirMatches(const QString& dir) const
{
    // thousands of files, a few folders: the paths are cleaned once per folder, not per row
    if (const auto it = m_dirMatches.constFind(dir); it != m_dirMatches.constEnd())
        return *it;
    if (m_dirMatches.size() >= 4096)
        m_dirMatches.clear();
    const bool match = m_withSubdirs ? atOrBelow(dir, m_filterPath) : sameDir(dir, m_filterPath);
    m_dirMatches.insert(dir, match);
    return match;
}

} // namespace eMule
