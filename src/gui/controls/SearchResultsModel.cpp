#include "pch.h"
/// @file SearchResultsModel.cpp
/// @brief Table model for search results — implementation.

#include "controls/SearchResultsModel.h"
#include "controls/ChangedRows.h"
#include "controls/ConfidenceStyle.h"
#include "controls/KnownTypeStyle.h"
#include "app/SkinColors.h"
#include "app/SkinIcons.h"

#include "media/MediaInfo.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "search/SearchFile.h"
#include "utils/Appearance.h"
#include "utils/ColorUtils.h"
#include "utils/CountryFlags.h"
#include "utils/FileTypeIcons.h"
#include "utils/FileTypeText.h"
#include "utils/Opcodes.h"
#include "utils/RatingIcons.h"
#include "utils/SearchMethods.h"
#include "utils/StringUtils.h"
#include "utils/ArgStr.h"
#include "utils/CandidateName.h"
#include "utils/SearchMerge.h"

#include <QColor>
#include <QDateTime>
#include <QLocale>
#include <QGuiApplication>
#include <QFileInfo>
#include <QHash>
#include <QIcon>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include "utils/DateTimeFormat.h"

namespace eMule {

namespace {

/// An ed3k filter list's verdict (filter-list.md §1 Verdict).
QString ed3kVerdictName(int verdict)
{
    switch (verdict) {
    case 1: return SearchResultsModel::tr("Fake");
    case 2: return SearchResultsModel::tr("Harmful");
    case 3: return SearchResultsModel::tr("Spam");
    case 4: return SearchResultsModel::tr("Good");
    default: return {};
    }
}

/// The Confidence column of an ed3k row a filter list judged: "Fake (list)", "(own)".
QString ed3kVerdictText(const SearchResultRow& r)
{
    QString text = ed3kVerdictName(r.ed3kVerdict);
    if (!text.isEmpty())
        text += QStringLiteral(" (%1)").arg(r.ed3kOwn ? SearchResultsModel::tr("own") : r.ed3kBy);
    else if (r.ed3kHidden)
        text = r.ed3kBy;   // no verdict: the core's decline.txt hides it
    if (r.ed3kHidden)
        text = SearchResultsModel::tr("Hidden: %1").arg(text);
    return text;
}

/// §3: the user can always see why: the list, its reason, a disagreement.
QString ed3kVerdictTooltip(const SearchResultRow& r)
{
    QStringList lines;
    const QString by = r.ed3kOwn ? SearchResultsModel::tr("your own verdict") : r.ed3kBy;
    if (r.ed3kVerdict != 0)
        lines << SearchResultsModel::tr("ed3k filter list: %1, by %2").arg(ed3kVerdictName(r.ed3kVerdict), by);
    if (!r.ed3kReason.isEmpty())
        lines << SearchResultsModel::tr("Reason: %1").arg(r.ed3kReason);
    if (r.ed3kDisagree)
        lines << SearchResultsModel::tr("Lists disagree on this file: marked only");
    if (r.ed3kHidden)
        lines << SearchResultsModel::tr("Hidden by the list's mode; \"Show anyway\" in the menu shows it");
    if (r.ed3kShown)
        lines << SearchResultsModel::tr("Shown anyway (your choice)");
    return lines.join(QLatin1Char('\n'));
}

/// MFC SearchListCtrl.cpp:1413-1416, 1493-1504: 13 steps from the text colour toward blue,
/// one per source after the first. Dark mode heads for the palette's link blue instead —
/// pure blue is unreadable on a dark list.
QColor availabilityShade(int64_t sources)
{
    constexpr int64_t kShades = 13;   // MFC AVBLYSHADECOUNT
    const int64_t step = std::clamp<int64_t>(sources - 1, 0, kShades - 1);
    if (step == 0)
        return {};
    const bool dark = isDarkScheme();
    const QPalette pal = QGuiApplication::palette();
    const SkinColors& skin = SkinColors::instance();
    const QColor base = skin.color(QStringLiteral("SearchResultsLvFg_AvblyBase"))
                            .value_or(dark ? pal.color(QPalette::Link) : QColor(0, 0, 255));
    // from the list's own text colour, as MFC (GetTextColor)
    const QColor text = skin.listColor(QStringLiteral("searchResults"), u"Fg")
                            .value_or(pal.color(QPalette::Text));
    return blend(text, base,
                 static_cast<qreal>(step) / static_cast<qreal>(kShades));
}

/// MFC CSearchFile::IsComplete (SearchFile.cpp:382-396): -1 unknown, 1 complete, 0 not.
int completeness(const SearchResultRow& r)
{
    // eNode torrent/Usenet rows carry no eD2K completeness; an ed3k row does
    if (r.isKad || (r.isMeta() && !r.isEd3k()))
        return -1;
    // Found on Kad by the server: Kad seldom says how many sources are complete,
    // so a zero is "not reported", not "nobody has it all"
    if (r.kadOrigin && r.completeSourceCount == 0)
        return -1;
    if (r.inDirectory && r.sourceCount == 1 && r.completeSourceCount == 0)
        return -1;   // a browsed file: nobody said how complete it is
    return r.sourceCount > 0 && r.completeSourceCount > 0 ? 1 : 0;
}

/// MFC GetCompleteSourcesDisplayString (SearchListCtrl.cpp:444-482).
QString completeSourcesText(const SearchResultRow& r, const SearchSourceCounts& counts)
{
    int complete = counts.state;
    int64_t completeSources = counts.complete;
    if (complete < 0 && !r.isMeta() && static_cast<uint64_t>(r.fileSize) <= PARTSIZE) {
        complete = 1;   // a single part is complete wherever it is found
        if (r.inDirectory)
            completeSources = 1;
    }
    if (complete < 0)
        return QStringLiteral("?");

    const bool ext = thePrefs.showExtControls();
    if (complete == 0)
        return ext ? QStringLiteral("0% (0)") : QStringLiteral("0%");
    if (counts.sources == 0 || completeSources == 0)
        return SearchResultsModel::tr("Yes");

    QString text = QStringLiteral("%1%").arg(completeSources * 100 / counts.sources);
    if (ext)
        text += QStringLiteral(" (%1)").arg(completeSources);
    return text;
}

/// Format media length in seconds to mm:ss or hh:mm:ss.
QString formatLength(int64_t seconds)
{
    if (seconds <= 0)
        return {};
    if (seconds < 3600)
        return QStringLiteral("%1:%2")
            .arg(seconds / 60)
            .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2:%3")
        .arg(seconds / 3600)
        .arg((seconds % 3600) / 60, 2, 10, QLatin1Char('0'))
        .arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

/// MFC "%u Kbit/s" (IDS_KBITSSEC).
QString formatBitrate(int64_t bitrate)
{
    if (bitrate <= 0)
        return {};
    return QStringLiteral("%1 Kbit/s").arg(bitrate);
}

/// MFC's Availability cell: the count, and in advanced mode the publishers (Kad) or
/// named clients (server) behind it (SearchListCtrl.cpp:1555-1567).
QString availabilityText(const SearchResultRow& r, int64_t sources)
{
    QString text = QString::number(sources);
    if (thePrefs.showExtControls() && !r.isMeta()) {
        const int detail = r.isKad ? r.kadPublishers : r.clientCount;
        if (detail > 0)
            text += QStringLiteral(" (%1)").arg(detail);
    }
    return text;
}

/// Complete sources as a share of all, the way MFC sorts the column.
qint64 completePercent(const SearchSourceCounts& c)
{
    return c.sources > 0 ? c.complete * 100 / c.sources : 0;
}

/// "Feeds Download" sorts after every known type
constexpr int kFeedsSortKey = 100;

/// Sources of one row alone. A torrent's are its seeders, so all complete.
SearchSourceCounts ownCounts(const SearchResultRow& r)
{
    if (r.isTorrent())
        return {r.sourceCount, r.sourceCount, r.sourceCount > 0 ? 1 : 0};
    return {r.sourceCount, r.completeSourceCount, completeness(r)};
}

QString networkNameOf(const SearchResultRow& r)
{
    return r.isTorrent() ? networkName(Ed3kJoin::Torrent) : r.isEd3k() ? QStringLiteral("ed3k") : QStringLiteral("eD2K");
}

} // anonymous namespace

bool SearchResultRow::knownIncomplete() const
{
    if (isTorrent())
        return sourceCount == 0;
    // Kad sources are the publishers' complete count; a web page states none
    if (isKad || (kadOrigin && !webOrigin))
        return sourceCount == 0 && completeSourceCount == 0;
    return !isMeta() || isEd3k() ? !webOrigin && completeness(*this) == 0 : false;
}

QString SearchResultRow::ed2kLink(const QString& name) const
{
    // never mint ed2k:// for a meta pseudo-hash; an ed3k row's MD4 is its publisher's (§7.4)
    const QString md4 = ed2kHash();
    if (md4.isEmpty())
        return {};
    return ed2kFileLink(name.isEmpty() ? fileName : name, static_cast<uint64>(fileSize), md4);
}

QString SearchResultRow::magnetLink(const QString& name) const
{
    const QString md4 = ed2kHash();
    if (md4.isEmpty())
        return magnet;   // server-supplied for torrents; Usenet has none

    // the form ED2KLink::parseMagnetLink reads back
    return QStringLiteral("magnet:?xt=urn:ed2k:%1&xl=%2&dn=%3")
        .arg(argStr(md4.toUpper()),
             argStr(fileSize),
             QString::fromUtf8(QUrl::toPercentEncoding(name.isEmpty() ? fileName : name)));
}

QCborMap SearchResultRow::metaRef() const
{
    return {{QStringLiteral("name"), fileName},
            {QStringLiteral("metaKind"), metaKind},
            {QStringLiteral("metaCatalogId"), metaCatalogId},
            {QStringLiteral("metaIndexerResult"), metaIndexerResult},
            {QStringLiteral("metaServers"), metaServers}};
}

QCborMap SearchResultRow::fileRef() const
{
    QCborArray names;
    for (const SearchChildRow& child : children)
        names.append(child.fileName);

    // A row saved before the seed was kept: a server result's root is as good, as
    // long as no name it was found under says otherwise.
    QString seed = aichSeed;
    bool vouched = aichVouched;
    if (seed.isEmpty() && !isKad && !aichHash.isEmpty()
        && std::ranges::none_of(children, [this](const SearchChildRow& child) {
               return !child.aichHash.isEmpty() && child.aichHash != aichHash;
           })) {
        seed = aichHash;
        vouched = true;
    }
    return {{QStringLiteral("name"), fileName},
            {QStringLiteral("names"), names},
            {QStringLiteral("directory"), directory},
            {QStringLiteral("previewPossible"), previewPossible},
            {QStringLiteral("clients"), clients},
            {QStringLiteral("aichSeed"), seed},
            {QStringLiteral("aichVouched"), vouched},
            {QStringLiteral("aichVoters"), aichVoters},
            {QStringLiteral("size"), static_cast<qint64>(fileSize)},
            {QStringLiteral("type"), fileType},
            {QStringLiteral("sources"), static_cast<qint64>(sourceCount)},
            {QStringLiteral("completeSources"), static_cast<qint64>(completeSourceCount)},
            {QStringLiteral("isKad"), isKad},
            {QStringLiteral("isSpam"), isSpam},
            {QStringLiteral("artist"), artist},
            {QStringLiteral("album"), album},
            {QStringLiteral("title"), title},
            {QStringLiteral("codec"), codec},
            {QStringLiteral("length"), static_cast<qint64>(length)},
            {QStringLiteral("bitrate"), static_cast<qint64>(bitrate)},
            // an ed3k row: the daemon keys its notes and details on the root
            {QStringLiteral("ed3kRoot"), ed3kRoot},
            {QStringLiteral("ed3kEd2k"), ed3kEd2k},
            {QStringLiteral("ed3kSetFiles"), ed3kSetFiles},
            {QStringLiteral("ed3kSetSize"), static_cast<qint64>(ed3kSetSize)}};
}

SearchResultsModel::SearchResultsModel(QObject* parent)
    : QAbstractItemModel(parent)
{
    // a linked row (PAR2, torrent file, merged) is also shown as a child: its child row changes along
    connect(this, &QAbstractItemModel::dataChanged, this,
            [this](const QModelIndex& topLeft, const QModelIndex& bottomRight, const QList<int>& roles) {
                // and the row it is merged into: its counts include it
                if (m_linkOwner.isEmpty() || topLeft.parent().isValid())
                    return;
                for (int row = topLeft.row(); row <= bottomRight.row(); ++row) {
                    if (row < 0 || row >= static_cast<int>(m_rows.size()))
                        continue;
                    const quintptr uid = m_rows[static_cast<size_t>(row)].uid;
                    if (const QModelIndex first = linkChildIndex(uid, topLeft.column()); first.isValid())
                        emit dataChanged(first, first.siblingAtColumn(bottomRight.column()), roles);
                    if (!m_merged.contains(uid))
                        continue;
                    if (const int owner = rowOfUid(m_linkOwner.value(uid)); owner >= 0)
                        emit dataChanged(index(owner, 0), index(owner, ColCount - 1));
                }
            });
}

QModelIndex SearchResultsModel::index(int row, int column, const QModelIndex& parent) const
{
    if (!hasIndex(row, column, parent))
        return {};
    // Files carry internalId 0, a name row its file's uid (rows shift, uids do not)
    if (!parent.isValid())
        return createIndex(row, column, quintptr(0));
    if (parent.internalId() == 0)
        return createIndex(row, column, m_rows[static_cast<size_t>(parent.row())].uid);
    return {};
}

QModelIndex SearchResultsModel::parent(const QModelIndex& index) const
{
    if (!index.isValid() || index.internalId() == 0)
        return {};
    const int row = rowOfUid(index.internalId());
    return row < 0 ? QModelIndex{} : createIndex(row, 0, quintptr(0));
}

int SearchResultsModel::rowCount(const QModelIndex& parent) const
{
    if (!parent.isValid())
        return static_cast<int>(m_rows.size());
    if (parent.internalId() != 0 || parent.column() != 0
        || parent.row() >= static_cast<int>(m_rows.size()))
        return 0;
    const SearchResultRow& r = m_rows[static_cast<size_t>(parent.row())];
    return static_cast<int>(r.children.size()) + static_cast<int>(m_links.value(r.uid).size());
}

int SearchResultsModel::columnCount(const QModelIndex& /*parent*/) const
{
    return ColCount;
}

const SearchResultRow* SearchResultsModel::resultAt(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_rows.size()))
        return nullptr;
    return &m_rows[static_cast<size_t>(row)];
}

SearchResultRef SearchResultsModel::resultAt(const QModelIndex& index) const
{
    if (!index.isValid() || index.model() != this)
        return {};
    if (index.internalId() == 0)
        return {resultAt(index.row()), nullptr};

    const SearchResultRow* file = resultAt(rowOfUid(index.internalId()));
    if (!file || index.row() < 0)
        return {};
    const int names = static_cast<int>(file->children.size());
    if (index.row() >= names) {
        // a linked row (PAR2, merged): the file itself, not a name
        const QList<quintptr> kids = m_links.value(file->uid);
        const int k = index.row() - names;
        return k < kids.size() ? SearchResultRef{resultAt(rowOfUid(kids[k])), nullptr} : SearchResultRef{};
    }
    return {file, &file->children[static_cast<size_t>(index.row())]};
}

QVariant SearchResultsModel::foreground(const SearchResultRow& r, int64_t sources, int column,
                                        bool child) const
{
    // MFC SearchListCtrl.cpp:1381-1417: what we have or had wins (shared with
    // IndexerResultsModel), then spam in grey text, then the availability shade —
    // a name row shades by its own count.
    // SearchListCtrl.cpp:1452-1459: this one cell goes red for a file nobody has
    // complete, over whatever colour the row has. Unknown (-1) stays uncoloured.
    if (!child && column == ColComplete && countsOf(r).state == 0)
        return roleColor(TextRole::Error);
    // The verdict colours its own cell only; the row keeps its meaning.
    if (!child && column == ColConfidence) {
        if (const QColor c = confidenceColor(r.confidence); c.isValid())
            return c;
    }
    if (const QColor c = knownTypeColor(r.knownType, isDownloadPaused(r)); c.isValid())
        return c;
    if (r.isSpam && thePrefs.enableSearchResultFilter())
        return dimmedText(0.5);   // COLOR_GRAYTEXT
    if (const QColor c = availabilityShade(sources); c.isValid())
        return c;
    return {};
}

QVariant SearchResultsModel::childData(const SearchResultRow& r, const SearchChildRow& c,
                                       int column, int role) const
{
    // MFC GetItemDisplayText: a name row leaves Size, Complete Sources, Type and
    // File ID blank (SearchListCtrl.cpp:1541-1654).
    if (role == Qt::DisplayRole) {
        switch (column) {
        case ColFileName:     return c.fileName;
        case ColAvailability: return QString::number(c.sourceCount);
        case ColArtist:       return c.artist;
        case ColAlbum:        return c.album;
        case ColTitle:        return c.title;
        case ColLength:       return formatLength(c.length);
        case ColBitrate:      return formatBitrate(c.bitrate);
        case ColCodec:        return codecDisplayName(c.codec);
        case ColKnown:        return knownTypeString(r.knownType);
        case ColFolder:       return c.directory;
        case ColAichHash:     return c.aichHash;
        default:              return {};
        }
    }

    if (role == Qt::UserRole) {
        switch (column) {
        case ColFileName:     return c.fileName;
        case ColAvailability: return QVariant::fromValue(c.sourceCount);
        case ColAichHash:     return c.aichHash;
        default:              return {};
        }
    }

    if (role == Qt::ForegroundRole)
        return foreground(r, c.sourceCount, column, /*child*/ true);

    return {};
}

QVariant SearchResultsModel::data(const QModelIndex& index, int role) const
{
    const SearchResultRef ref = resultAt(index);
    if (!ref)
        return {};
    const SearchResultRow& r = *ref.row;

    // MFC's LVCFMT_RIGHT columns (SearchListCtrl.cpp:263-272)
    if (role == Qt::TextAlignmentRole) {
        switch (index.column()) {
        case ColSize: case ColAvailability: case ColComplete: case ColLength: case ColBitrate:
            return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
        default:
            return static_cast<int>(Qt::AlignLeft | Qt::AlignVCenter);
        }
    }

    if (role == FilterRole)
        return index.column() == ColNetworks         ? networksText(r)
             : index.column() == ColAudioLanguages || index.column() == ColSubtitles ? data(index, Qt::UserRole)
                                                     : data(index, Qt::DisplayRole);
    if (index.column() == ColNetworks && (role == Qt::DecorationRole || role == Qt::DisplayRole || role == Qt::ToolTipRole))
        return transferNetsCell(networksOf(r), role, networksText(r));
    if (role == ChildRole)
        return ref.child != nullptr;
    if (role == SpamRole)
        return r.isSpam && thePrefs.enableSearchResultFilter();

    if (ref.child)
        return childData(r, *ref.child, index.column(), role);

    if (index.column() == ColAudioLanguages && role != Qt::ForegroundRole)
        return languagesOf(r, role);
    if (index.column() == ColSubtitles && role != Qt::ForegroundRole) {
        const SearchResultRow& from = rowStating(r, &SearchResultRow::subtitleLanguages);
        return role == Qt::ToolTipRole && from.subtitleLanguages.isEmpty()
            ? QVariant() : CountryFlags::languagesCell(from.subtitleLanguages, from.subtitleLanguagesOwn, role);
    }
    if (index.column() == ColVideoQuality && role != Qt::ForegroundRole)
        return videoQualityCell(rowStating(r, &SearchResultRow::videoQuality).videoQuality, role);

    if (role == Qt::DisplayRole) {
        switch (index.column()) {
        case ColFileName:
            return r.isEd3kFolder() ? tr("%1 (%n file(s), %2)", nullptr, r.ed3kSetFiles)
                                          .arg(argStr(r.fileName), argStr(formatByteSize(r.ed3kSetSize)))
                                    : r.fileName;
        // size 0: a stream on a web row; a container or a magnet states none
        case ColSize:
            if (r.fileSize == 0 && r.isMeta())
                return r.isWeb() ? tr("Stream") : QString();
            return formatByteSize(r.shownSize());
        case ColAvailability: return availabilityText(r, countsOf(r).sources);
        case ColComplete:     return completeSourcesText(r, countsOf(r));
        case ColType:         return r.isEd3kFolder() ? tr("Folder") : fileTypeText(r.fileType, r.fileName);
        case ColArtist:       return r.artist;
        case ColAlbum:        return r.album;
        case ColTitle:        return r.title;
        case ColLength:       return formatLength(r.length);
        case ColBitrate:      return formatBitrate(r.bitrate);
        case ColCodec:        return codecDisplayName(r.codec);
        case ColKnown:        return feeds(r).isEmpty() ? knownTypeString(r.knownType) : tr("Feeds Download");
        case ColSeen:         return seenText(r);
        case ColConfidence:
            // an ed3k row a filter list judged: the verdict and who said it (filter-list §3)
            if (r.isEd3k() && (r.ed3kVerdict != 0 || r.ed3kHidden))
                return ed3kVerdictText(r);
            return confidenceText(r.confidence, r.fakeScore);
        case ColFileID:       return r.isMeta() ? QString{} : r.hash;
        case ColFolder:       return r.directory;
        case ColAichHash:     return r.aichHash;
        case ColLocalFolder:  return r.localFolder;
        default: break;
        }
    }

    if (role == Qt::ToolTipRole && index.column() == ColLocalFolder && !r.localFolder.isEmpty())
        return r.localFolder;
    if (role == Qt::ToolTipRole && (index.column() == ColAvailability || index.column() == ColComplete))
        return countsTooltip(r);
    if (role == Qt::ToolTipRole && index.column() == ColKnown) {
        const QString name = feeds(r);
        return name.isEmpty() ? QString()
                              : tr("Same size and a like name as your download \"%1\":\nits data can be used there (candidate files).").arg(name);
    }
    if (role == Qt::ToolTipRole && r.isEd3k() && (r.ed3kVerdict != 0 || r.ed3kHidden)
        && (index.column() == ColConfidence || index.column() == ColFileName))
        return ed3kVerdictTooltip(r);
    if (role == Qt::ToolTipRole && index.column() == ColConfidence)
        return confidenceTooltip(r.confidence, r.fakeScore, r.fakeReasons);
    if (role == Qt::ToolTipRole && index.column() == ColFileName && m_twins.contains(r.uid))
        return twinsTooltip(r);

    if (role == Qt::DecorationRole && index.column() == ColFileName) {
        // Spam takes the rating mark's place rather than sitting beside it --
        // MFC SearchListCtrl.cpp:1276-1278. A result flagged as spam has nothing
        // useful to say about quality, so the two never compete for the cell.
        const FileMark mark = r.isSpam ? FileMark::Spam
                                       : ratingMark(r.hasComment, r.userRating);
        // No container mark and no own-comment overlay: these files are on other
        // people's disks, so we have neither their bytes nor a comment to publish.
        // MFC's search list registers the overlay image and then never draws it.
        // eNode torrent/Usenet rows keep their type icon and add their network
        // (the toolbar icons) right after it, and so does a file the server found on
        // Kad or a web page; eD2K rows beside them keep the slot blank.
        QString network;
        if (r.isUsenet())
            network = QStringLiteral(":/icons/Usenet.ico");
        else if (r.isTorrent())
            network = QStringLiteral(":/icons/Torrent.ico");
        else if (r.isWeb())
            network = QStringLiteral(":/icons/Web.ico");
        else if (r.isContainer())
            network = QStringLiteral(":/icons/DLC.ico");
        else if (r.isEd3k())
            network = QStringLiteral(":/icons/Ed3k.ico");  // ed3k: Mars + donkey (no MFC original)
        else if (m_twins.contains(r.uid))
            network = QStringLiteral(":/icons/Torrent.ico");   // #300: a torrent of it in this row
        else if (r.webOrigin)
            network = QStringLiteral(":/icons/WebEd2k.ico");
        else if (r.kadOrigin)
            network = QStringLiteral(":/icons/Kad.ico");
        else if (m_hasMeta)
            network = kEmptyBadge;
        if (r.isEd3kFolder())
            return fileMarksIcon(skinIcon(QStringLiteral(":/icons/FolderOpen.ico")), QStringLiteral("ed3kFolder"),
                                 ContainerMark::None, /*ownComment*/ false, mark, network);
        return fileMarksIcon(r.fileType, r.fileName, ContainerMark::None,
                             /*ownComment*/ false, mark, network);
    }

    // Raw values for sorting
    if (role == Qt::UserRole) {
        switch (index.column()) {
        case ColFileName:     return r.fileName;
        case ColSize:         return QVariant::fromValue(r.shownSize());
        case ColAvailability: return QVariant::fromValue(countsOf(r).sources);
        // By share, as MFC (SearchListCtrl.cpp:637-640)
        case ColComplete:     return QVariant::fromValue(completePercent(countsOf(r)));
        // By the name shown, then by extension (SearchListCtrl.cpp:642-648)
        case ColType:         return QString((r.isEd3kFolder() ? tr("Folder") : fileTypeText(r.fileType, r.fileName)) + u'\n'
                                             + QFileInfo(r.fileName).suffix().toLower());
        case ColArtist:       return r.artist;
        case ColAlbum:        return r.album;
        case ColTitle:        return r.title;
        case ColLength:       return QVariant::fromValue(r.length);
        case ColBitrate:      return QVariant::fromValue(r.bitrate);
        case ColCodec:        return r.codec;
        case ColKnown:        return feeds(r).isEmpty() ? r.knownType : kFeedsSortKey;
        // Oldest acquaintance first; what was never seen sorts last.
        case ColSeen:         return r.seenBefore ? QVariant::fromValue<qint64>(r.firstSeen)
                                                  : QVariant::fromValue<qint64>(std::numeric_limits<qint64>::max());
        case ColConfidence:   return confidenceSortKey(r.confidence, r.fakeScore);
        case ColFileID:       return r.hash;
        case ColFolder:       return r.directory;
        case ColAichHash:     return r.aichHash;
        case ColLocalFolder:  return r.localFolder;
        case ColNetworks:     return networksText(r);
        default: break;
        }
    }

    if (role == Qt::ForegroundRole)
        return foreground(r, countsOf(r).sources, index.column(), /*child*/ false);

    return {};
}

QString SearchResultsModel::seenText(const SearchResultRow& r)
{
    if (!r.seenBefore)
        return {};
    const QString since = toDisplayString(QDateTime::fromSecsSinceEpoch(r.firstSeen).date());
    // More than one name for the same content is worth a look.
    return r.seenNames > 1 ? tr("%1 · %n name(s)", nullptr, r.seenNames).arg(since) : since;
}

QVariant SearchResultsModel::videoQualityCell(const QStringList& quality, int role)
{
    switch (role) {
    case Qt::DisplayRole: return quality.join(u' ');
    case Qt::UserRole:    return videoQualityRank(quality);
    case Qt::ToolTipRole:
        return quality.isEmpty() ? QVariant()
                                 : tr("Read from the name or stated by the indexer, not checked.\n"
                                      "HDR: high dynamic range, DV: Dolby Vision.");
    default:              return {};
    }
}

QVariant SearchResultsModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};

    switch (section) {
    case ColFileName:     return tr("File Name");
    case ColSize:         return tr("Size");
    case ColAvailability: return tr("Availability");
    case ColComplete:     return tr("Complete Sources");
    case ColType:         return tr("Type");
    case ColArtist:       return tr("Artist");
    case ColAlbum:        return tr("Album");
    case ColTitle:        return tr("Title");
    case ColLength:       return tr("Length");
    case ColBitrate:      return tr("Bitrate");
    case ColCodec:        return tr("Codec");
    case ColKnown:        return tr("Known");
    case ColSeen:         return tr("Seen");
    case ColConfidence:   return tr("Confidence");
    case ColFileID:       return tr("File ID");
    case ColFolder:       return tr("Folder");
    case ColAichHash:     return tr("AICH Hash");
    case ColLocalFolder:  return tr("Local Folder");
    case ColNetworks:     return tr("Networks");
    case ColAudioLanguages: return tr("Audio Languages");
    case ColVideoQuality: return tr("Video Quality");
    case ColSubtitles:    return tr("Subtitles");
    default:              return {};
    }
}

QString SearchResultsModel::hashAt(int row) const
{
    if (const SearchResultRow* r = resultAt(row))
        return r->hash;
    return {};
}

void SearchResultsModel::setKnownType(int row, int knownType)
{
    if (row < 0 || row >= static_cast<int>(m_rows.size()))
        return;
    auto& r = m_rows[static_cast<size_t>(row)];
    if (r.knownType == knownType)
        return;
    r.knownType = knownType;
    emit dataChanged(index(row, 0), index(row, ColCount - 1));
}

void SearchResultsModel::setSpam(const QString& hash, bool spam)
{
    for (int row = 0; row < static_cast<int>(m_rows.size()); ++row) {
        auto& r = m_rows[static_cast<size_t>(row)];
        if (r.isSpam == spam || r.hash.compare(hash, Qt::CaseInsensitive) != 0)
            continue;
        r.isSpam = spam;
        emit dataChanged(index(row, 0), index(row, ColCount - 1));
    }
}

void SearchResultsModel::updateKnownTypes(const QHash<QString, int>& typesByHash)
{
    for (int i = 0; i < static_cast<int>(m_rows.size()); ++i) {
        auto it = typesByHash.find(m_rows[static_cast<size_t>(i)].hash);
        if (it != typesByHash.end() && m_rows[static_cast<size_t>(i)].knownType != it.value()) {
            m_rows[static_cast<size_t>(i)].knownType = it.value();
            emit dataChanged(index(i, 0), index(i, ColCount - 1));
        }
    }
}

void SearchResultsModel::updateLocalFolders(const QHash<QString, QString>& foldersByHash)
{
    for (int i = 0; i < static_cast<int>(m_rows.size()); ++i) {
        auto& r = m_rows[static_cast<size_t>(i)];
        const auto it = foldersByHash.constFind(r.hash);
        if (it != foldersByHash.cend() && r.localFolder != it.value()) {
            r.localFolder = it.value();
            const QModelIndex cell = index(i, ColLocalFolder);
            emit dataChanged(cell, cell);
        }
    }
}

void SearchResultsModel::setUsenetReleaseKnownType(const QString& hash, int knownType)
{
    SearchResultRow probe;
    probe.hash = hash;
    probe.metaKind = 3;
    const QString key = probe.usenetReleaseKey();
    if (key.isEmpty()) {
        updateKnownTypes({{hash, knownType}});
        return;
    }
    updateUsenetKnownTypes({{key, knownType}});
}

QHash<QString, QString> SearchResultsModel::usenetReleaseTitles() const
{
    QHash<QString, QString> titles;
    for (const auto& r : m_rows)
        if (r.isUsenetWholeSet())
            titles.insert(r.usenetReleaseKey(), r.fileName);
    return titles;
}

void SearchResultsModel::updateUsenetKnownTypes(const QHash<QString, int>& typesByRelease)
{
    for (int i = 0; i < static_cast<int>(m_rows.size()); ++i) {
        auto& r = m_rows[static_cast<size_t>(i)];
        const QString key = r.usenetReleaseKey();
        if (key.isEmpty())
            continue;
        const auto it = typesByRelease.find(key);
        if (it != typesByRelease.end() && r.knownType != it.value()) {
            r.knownType = it.value();
            emit dataChanged(index(i, 0), index(i, ColCount - 1));
        }
    }
}

void SearchResultsModel::setPausedLookup(PausedLookup lookup)
{
    m_isPaused = std::move(lookup);
}

void SearchResultsModel::setFeedLookup(FeedLookup lookup)
{
    m_feeds = std::move(lookup);
}

void SearchResultsModel::setMergeNetworks(bool on)
{
    if (std::exchange(m_mergeNetworks, on) != on)
        refreshMerged();
}

void SearchResultsModel::refreshMerged()
{
    updateTwins();
    updateLinks();
}

bool SearchResultsModel::knownIncomplete(const SearchResultRow& r) const
{
    return r.knownIncomplete()
        && std::ranges::all_of(twinsOf(r), [](const SearchResultRow* t) { return t->knownIncomplete(); });
}

void SearchResultsModel::setResults(std::vector<SearchResultRow> incoming)
{
    // Incremental, not a reset: the list is refetched while a search runs, and a
    // reset would collapse every expanded file and drop the selection.
    QHash<QString, size_t> incomingByHash;
    incomingByHash.reserve(static_cast<qsizetype>(incoming.size()));
    for (size_t i = 0; i < incoming.size(); ++i)
        incomingByHash.insert(incoming[i].hash, i);

    // Rows that cannot be told apart by hash: nothing to match on, start over
    if (incomingByHash.size() != static_cast<qsizetype>(incoming.size())) {
        beginResetModel();
        m_links.clear();
        m_linkOwner.clear();
        m_twins.clear();
        m_merged.clear();
        m_rows = std::move(incoming);
        for (auto& row : m_rows)
            row.uid = m_nextUid++;
        reindexRows();
        endResetModel();
        updateHasMeta();
        updateTwins();
        updateLinks();
        emit linksChanged();
        return;
    }

    // 1. Files that left. Reindexed before endRemoveRows(), where views start asking
    //    parent() of the name rows under the shifted files.
    //    Bottom-up and a run at a time.
    const auto left = [&](int row) { return !incomingByHash.contains(m_rows[static_cast<size_t>(row)].hash); };
    for (int last = static_cast<int>(m_rows.size()) - 1; last >= 0; --last) {
        if (!left(last))
            continue;
        int first = last;
        while (first > 0 && left(first - 1))
            --first;
        beginRemoveRows({}, first, last);
        m_rows.erase(m_rows.begin() + first, m_rows.begin() + last + 1);
        reindexRows();
        endRemoveRows();
        last = first;
    }

    // 2. Files that stayed: names first, then the row itself
    ChangedRows touched;
    QSet<QString> existing;
    existing.reserve(static_cast<qsizetype>(m_rows.size()));
    for (size_t i = 0; i < m_rows.size(); ++i) {
        existing.insert(m_rows[i].hash);
        SearchResultRow& fresh = incoming[incomingByHash.value(m_rows[i].hash)];
        fresh.uid = m_rows[i].uid;
        if (fresh == m_rows[i])
            continue;
        setChildren(static_cast<int>(i), std::move(fresh.children));
        fresh.children = std::move(m_rows[i].children);
        m_rows[i] = std::move(fresh);
        touched.add(static_cast<int>(i));
    }
    touched.flush([this](int first, int last) { emit dataChanged(index(first, 0), index(last, ColCount - 1)); });

    // 3. New files, appended in one batch
    std::vector<SearchResultRow> toInsert;
    QSet<QString> queued;
    for (auto& row : incoming) {
        if (existing.contains(row.hash) || queued.contains(row.hash))
            continue;
        queued.insert(row.hash);
        toInsert.push_back(std::move(row));
    }
    if (!toInsert.empty()) {
        const int first = static_cast<int>(m_rows.size());
        beginInsertRows({}, first, first + static_cast<int>(toInsert.size()) - 1);
        for (auto& row : toInsert) {
            row.uid = m_nextUid++;
            m_rowByUid.insert(row.uid, static_cast<int>(m_rows.size()));
            m_rows.push_back(std::move(row));
        }
        endInsertRows();
    }
    updateHasMeta();
    updateTwins();
    updateLinks();
}

bool SearchResultsModel::mergeResults(std::vector<SearchResultRow> changed)
{
    if (changed.empty())
        return true;

    QHash<QString, int> rowByHash;
    rowByHash.reserve(static_cast<qsizetype>(m_rows.size()));
    for (size_t i = 0; i < m_rows.size(); ++i)
        rowByHash.insert(m_rows[i].hash, static_cast<int>(i));
    if (rowByHash.size() != static_cast<qsizetype>(m_rows.size()))
        return false;

    // dataChanged for the touched rows only: over the whole list it makes the sort
    // proxy go through every row again, several times a second while a search runs.
    ChangedRows touched;
    std::vector<SearchResultRow> toInsert;
    QSet<QString> queued;
    for (auto& fresh : changed) {
        const auto it = rowByHash.constFind(fresh.hash);
        if (it == rowByHash.constEnd()) {
            if (!queued.contains(fresh.hash)) {
                queued.insert(fresh.hash);
                toInsert.push_back(std::move(fresh));
            }
            continue;
        }
        const int row = it.value();
        SearchResultRow& current = m_rows[static_cast<size_t>(row)];
        setChildren(row, std::move(fresh.children));
        fresh.children = std::move(current.children);
        fresh.uid = current.uid;
        current = std::move(fresh);
        touched.add(row);
    }
    touched.flush([this](int first, int last) { emit dataChanged(index(first, 0), index(last, ColCount - 1)); });

    if (!toInsert.empty()) {
        const int first = static_cast<int>(m_rows.size());
        beginInsertRows({}, first, first + static_cast<int>(toInsert.size()) - 1);
        for (auto& row : toInsert) {
            row.uid = m_nextUid++;
            m_rowByUid.insert(row.uid, static_cast<int>(m_rows.size()));
            m_rows.push_back(std::move(row));
        }
        endInsertRows();
    }
    updateHasMeta();
    updateTwins();
    updateLinks();
    return true;
}

void SearchResultsModel::setChildren(int row, std::vector<SearchChildRow> incoming)
{
    auto& children = m_rows[static_cast<size_t>(row)].children;
    const QModelIndex parentIdx = index(row, 0);

    QHash<QString, size_t> incomingByName;
    for (size_t i = 0; i < incoming.size(); ++i)
        incomingByName.insert(incoming[i].fileName, i);

    for (int i = static_cast<int>(children.size()) - 1; i >= 0; --i) {
        if (!incomingByName.contains(children[static_cast<size_t>(i)].fileName)) {
            beginRemoveRows(parentIdx, i, i);
            children.erase(children.begin() + i);
            endRemoveRows();
        }
    }

    QSet<QString> existing;
    for (auto& child : children) {
        existing.insert(child.fileName);
        child = incoming[incomingByName.value(child.fileName)];
    }

    std::vector<SearchChildRow> toInsert;
    for (auto& child : incoming) {
        if (!existing.contains(child.fileName)) {
            existing.insert(child.fileName);
            toInsert.push_back(std::move(child));
        }
    }
    if (!toInsert.empty()) {
        const int first = static_cast<int>(children.size());
        beginInsertRows(parentIdx, first, first + static_cast<int>(toInsert.size()) - 1);
        for (auto& child : toInsert)
            children.push_back(std::move(child));
        endInsertRows();
    }
    if (!children.empty())
        emit dataChanged(index(0, 0, parentIdx),
                         index(static_cast<int>(children.size()) - 1, ColCount - 1, parentIdx));
}

void SearchResultsModel::removeRow(int row)
{
    if (row < 0 || row >= static_cast<int>(m_rows.size()))
        return;
    beginRemoveRows({}, row, row);
    m_rows.erase(m_rows.begin() + row);
    reindexRows();
    endRemoveRows();
    updateHasMeta();
    updateTwins();
    updateLinks();
}

void SearchResultsModel::removeChild(int row, int childRow)
{
    if (row < 0 || row >= static_cast<int>(m_rows.size()))
        return;
    auto& children = m_rows[static_cast<size_t>(row)].children;
    if (childRow < 0 || childRow >= static_cast<int>(children.size()))
        return;
    beginRemoveRows(index(row, 0), childRow, childRow);
    children.erase(children.begin() + childRow);
    endRemoveRows();
}

void SearchResultsModel::reindexRows()
{
    m_rowByUid.clear();
    for (size_t i = 0; i < m_rows.size(); ++i)
        m_rowByUid.insert(m_rows[i].uid, static_cast<int>(i));
}

void SearchResultsModel::updateHasMeta()
{
    const bool hasMeta = std::ranges::any_of(
        m_rows, [](const SearchResultRow& r) { return r.isMeta() || r.kadOrigin; });
    if (hasMeta == m_hasMeta)
        return;
    m_hasMeta = hasMeta;
    // The eD2K rows gain or lose their blank badge slot
    if (!m_rows.empty())
        emit dataChanged(index(0, ColFileName), index(resultCount() - 1, ColFileName),
                         {Qt::DecorationRole});
}

std::vector<const SearchResultRow*> SearchResultsModel::twinsOf(const SearchResultRow& r) const
{
    std::vector<const SearchResultRow*> out;
    for (const quintptr uid : m_twins.value(r.uid))
        if (const int row = rowOfUid(uid); row >= 0)
            out.push_back(&m_rows[static_cast<size_t>(row)]);
    return out;
}

bool SearchResultsModel::isMergedTwin(int row) const
{
    return row >= 0 && row < static_cast<int>(m_rows.size()) && m_merged.contains(m_rows[static_cast<size_t>(row)].uid);
}

bool SearchResultsModel::isGroupedRow(int row) const
{
    return row >= 0 && row < static_cast<int>(m_rows.size()) && !isMergedTwin(row)
        && m_linkOwner.contains(m_rows[static_cast<size_t>(row)].uid);
}

bool SearchResultsModel::isGroupedTorrentFile(int row) const
{
    return isGroupedRow(row) && m_rows[static_cast<size_t>(row)].isTorrent();
}

int SearchResultsModel::linkedChildSourceRow(const QModelIndex& index) const
{
    if (!index.isValid() || index.model() != this || index.internalId() == 0)
        return -1;
    const SearchResultRow* file = resultAt(rowOfUid(index.internalId()));
    if (!file)
        return -1;
    const int k = index.row() - static_cast<int>(file->children.size());
    const QList<quintptr> kids = m_links.value(file->uid);
    return k >= 0 && k < kids.size() ? rowOfUid(kids[k]) : -1;
}

QList<int> SearchResultsModel::linkedRows(int row) const
{
    QList<int> out;
    if (row < 0 || row >= static_cast<int>(m_rows.size()))
        return out;
    for (const quintptr uid : m_links.value(m_rows[static_cast<size_t>(row)].uid))
        if (const int r = rowOfUid(uid); r >= 0)
            out.append(r);
    return out;
}

void SearchResultsModel::updateTwins()
{
    QHash<quintptr, QList<quintptr>> twins;
    QSet<quintptr> merged;
    // the download is the eD2K or ed3k row's; candidate files (core) take the twins' bytes beside
    // it. Twins: torrent rows; eD2K rows too for an ed3k row of the same MD4 (one file, the two
    // downloads join) or an unknown one (an ed3k download takes eD2K candidates). Usenet, hoster
    // and web rows: no candidates
    // was: the matching itself here; now mergeSearchRows (utils/SearchMerge.h, the phone app too)
    if (m_mergeNetworks && thePrefs.ed3kEnabled() && thePrefs.ed3kCandidates()) {
        using Kind = SearchMergeRow::Kind;
        std::vector<SearchMergeRow> in;
        in.reserve(m_rows.size());
        for (const SearchResultRow& r : m_rows) {
            SearchMergeRow m;
            m.size = r.fileSize;
            m.name = r.fileName;
            for (const SearchChildRow& c : r.children)
                m.otherNames.append(c.fileName);
            if (r.isEd3k() && !r.ed3kRoot.isEmpty()) {
                m.kind = Kind::Ed3k;
                m.md4 = r.isEd3kFolder() ? QString() : r.ed3kEd2k;
                m.target = !r.inDirectory;
            } else if (!r.isMeta() && !r.inDirectory) {
                m.kind = Kind::Ed2k;
                m.md4 = r.hash;
            } else if (r.isTorrent() && !r.isIndexerOnly()) {
                m.kind = Kind::Torrent;
            }
            in.push_back(std::move(m));
        }
        const std::vector<int> into = mergeSearchRows(in, !thePrefs.disableEd2k(), thePrefs.btEnabled());
        for (size_t i = 0; i < into.size(); ++i)
            if (into[i] >= 0) {
                twins[m_rows[static_cast<size_t>(into[i])].uid].append(m_rows[i].uid);
                merged.insert(m_rows[i].uid);
            }
    }
    if (twins == m_twins && merged == m_merged)
        return;
    QSet<quintptr> touched;
    for (auto it = m_twins.cbegin(); it != m_twins.cend(); ++it)
        touched.insert(it.key());
    for (auto it = twins.cbegin(); it != twins.cend(); ++it)
        touched.insert(it.key());
    m_twins = std::move(twins);
    m_merged = std::move(merged);
    for (const quintptr uid : touched)
        if (const int row = rowOfUid(uid); row >= 0)
            emit dataChanged(index(row, 0), index(row, ColCount - 1));   // counts, networks, badge
    emit linksChanged();
}

QString SearchResultsModel::networksText(const SearchResultRow& r) const
{
    QStringList names;
    const auto add = [&names](const QString& name) {
        if (!name.isEmpty() && !names.contains(name))
            names.append(name);
    };
    const auto addRow = [&add](const SearchResultRow& row) {
        // eNode rows: a server's catalogue
        if (row.isEd3k())
            return add(searchMethodText(SearchType::Ed3k));
        // the configured indexers, alone or beside a server
        if (!row.metaIndexerResult.isEmpty()) {
            add(searchMethodText(row.isUsenet() ? SearchType::UsenetIndexer : SearchType::TorrentIndexer));
            if (row.isIndexerOnly())
                return;
        }
        if (row.isTorrent())
            return add(searchMethodText(SearchType::MetaTorrent));
        if (row.isUsenet())
            return add(searchMethodText(SearchType::MetaUsenet));
        if (row.isWeb() || row.isContainer() || row.webOrigin)
            return add(searchMethodText(SearchType::MetaWeb));
        if (row.isKad || (row.origins & SearchFile::OriginKad))
            add(searchMethodText(SearchType::Kademlia));
        if (row.kadOrigin)
            return add(tr("Kad (Server)"));   // the server found it there
        if (row.origins & SearchFile::OriginServer)
            add(searchMethodText(SearchType::Ed2kServer));
        if (row.origins & SearchFile::OriginGlobal)
            add(searchMethodText(SearchType::Ed2kGlobal));
        if (row.origins & SearchFile::OriginClient)
            add(tr("eD2K Client"));
    };
    addRow(r);
    for (const SearchResultRow* twin : twinsOf(r))
        addRow(*twin);
    return names.join(QStringLiteral(", "));
}

QVariant SearchResultsModel::languagesOf(const SearchResultRow& r, int role) const
{
    const SearchResultRow& from = rowStating(r, &SearchResultRow::audioLanguages);
    // no "unknown" on what has no sound
    if (role == Qt::ToolTipRole && from.audioLanguages.isEmpty()
        && r.fileType != QLatin1StringView(ED2KFTSTR_VIDEO) && r.fileType != QLatin1StringView(ED2KFTSTR_AUDIO))
        return {};
    return CountryFlags::languagesCell(from.audioLanguages, from.audioLanguagesOwn, role);
}

const SearchResultRow& SearchResultsModel::rowStating(const SearchResultRow& r, QStringList SearchResultRow::* list) const
{
    if (!(r.*list).isEmpty())
        return r;
    const auto twins = twinsOf(r);
    const auto it = std::ranges::find_if(twins, [list](const SearchResultRow* t) { return !(t->*list).isEmpty(); });
    return it != twins.end() ? **it : r;
}

QList<TransferNet> SearchResultsModel::networksOf(const SearchResultRow& r) const
{
    QList<TransferNet> nets;
    const auto add = [&nets](TransferNet n) {
        if (!nets.contains(n))
            nets << n;
    };
    const auto addRow = [&add](const SearchResultRow& row) {
        if (row.isEd3k())
            return add(TransferNet::Ed3k);
        if (row.isTorrent())
            return add(TransferNet::Torrent);
        if (row.isUsenet())
            return add(TransferNet::Usenet);
        if (row.isWeb() || row.isContainer())
            return add(TransferNet::Web);
        if (row.isKad || row.kadOrigin || (row.origins & SearchFile::OriginKad))
            add(row.webOrigin ? TransferNet::Web : TransferNet::Kad);
        if (!row.isKad || (row.origins & (SearchFile::OriginServer | SearchFile::OriginGlobal)))
            add(TransferNet::Ed2k);
    };
    addRow(r);
    for (const SearchResultRow* twin : twinsOf(r))
        addRow(*twin);
    return nets;
}

SearchSourceCounts SearchResultsModel::countsOf(const SearchResultRow& r) const
{
    SearchSourceCounts sum = ownCounts(r);
    if (!m_twins.contains(r.uid))
        return r.isTorrent() ? SearchSourceCounts{r.sourceCount, r.completeSourceCount, completeness(r)} : sum;
    for (const SearchResultRow* t : twinsOf(r)) {
        const SearchSourceCounts c = ownCounts(*t);
        sum.sources += c.sources;
        sum.complete += c.complete;
        // one network with a complete source is enough; unknown beats "nobody"
        if (sum.state != 1 && c.state != 0)
            sum.state = c.state;
    }
    return sum;
}

QString SearchResultsModel::countsTooltip(const SearchResultRow& r) const
{
    const auto twins = twinsOf(r);
    if (twins.empty())
        return {};
    QStringList lines;
    const auto add = [&lines](const SearchResultRow& row) {
        const SearchSourceCounts c = ownCounts(row);
        const QString sources = tr("%n source(s)", nullptr, static_cast<int>(c.sources));
        lines << (c.state < 0 ? QStringLiteral("%1: %2").arg(networkNameOf(row), sources)
                              : tr("%1: %2, %3 complete").arg(networkNameOf(row), sources).arg(c.complete));
    };
    add(r);
    for (const SearchResultRow* t : twins)
        add(*t);
    return lines.join(u'\n');
}

QString SearchResultsModel::feeds(const SearchResultRow& r) const
{
    return r.knownType == 0 && m_feeds ? m_feeds(r) : QString();
}

QString SearchResultsModel::twinsTooltip(const SearchResultRow& r) const
{
    QStringList ed2k, torrents;
    for (const SearchResultRow* t : twinsOf(r))
        (t->isTorrent() ? torrents : ed2k) << tr("%1 (%n source(s))", nullptr, static_cast<int>(t->sourceCount)).arg(t->fileName);
    QString text;
    if (!ed2k.isEmpty())
        text += tr("Also found on eD2K:") + u'\n' + ed2k.join(u'\n') + u'\n';
    if (!torrents.isEmpty())
        text += tr("Also found as a torrent:") + u'\n' + torrents.join(u'\n') + u'\n';
    return text + tr("Same size and a like name: checked while downloading, its data is used for this\ndownload too (candidate files). The rows below download one of them alone.");
}

namespace {

bool isParName(const QString& name)
{
    return name.endsWith(u".par2", Qt::CaseInsensitive);
}

/// "Movie.vol03+04.par2" → "movie"; "Movie.mkv.par2" → "movie.mkv"
QString parBase(const QString& name)
{
    static const QRegularExpression vol(QStringLiteral(R"(\.vol\d+[+-]\d+$)"),
                                        QRegularExpression::CaseInsensitiveOption);
    QString base = name.left(name.size() - 5).toLower();
    base.remove(vol);
    return base;
}

/// The main PAR2 file of a set ("Movie.par2"), not a recovery volume
bool isParIndex(const QString& name)
{
    return parBase(name) == name.left(name.size() - 5).toLower();
}

/// Name and up to 3 extensions stripped: "Movie.part01.rar" → movie.part01.rar, movie.part01, movie
QStringList nameStems(const QString& name)
{
    QStringList stems{name.toLower()};
    for (int i = 0; i < 3; ++i) {
        const QString& last = stems.constLast();
        const qsizetype dot = last.lastIndexOf(u'.');
        if (dot <= 0)
            break;
        stems.append(last.left(dot));
    }
    return stems;
}

} // namespace

SearchResultsModel::LinkGroups SearchResultsModel::parGroups() const
{
    // what each PAR2 row of a Usenet release goes under: a file of its base name
    // (same release first), else the release's whole-set row, its largest file,
    // or a recovery volume under its set's index PAR2
    LinkGroups groups;
    const bool anyPar = std::ranges::any_of(m_rows, [](const SearchResultRow& r) {
        return r.isUsenet() && !r.isUsenetWholeSet() && isParName(r.fileName);
    });
    if (anyPar) {
        QHash<QString, QList<size_t>> byStem;       // non-PAR Usenet rows
        QHash<QString, size_t> wholeSet;             // release key → whole-set row
        QHash<QString, size_t> largestFile;          // release key → largest non-PAR file row
        QHash<QString, QList<size_t>> parIndexByBase;
        for (size_t i = 0; i < m_rows.size(); ++i) {
            const SearchResultRow& r = m_rows[i];
            if (!r.isUsenet())
                continue;
            if (!r.isUsenetWholeSet() && isParName(r.fileName)) {
                if (isParIndex(r.fileName))
                    parIndexByBase[parBase(r.fileName)].append(i);
                continue;
            }
            for (const QString& stem : nameStems(r.fileName))
                byStem[stem].append(i);
            const QString key = r.usenetReleaseKey();
            if (key.isEmpty())
                continue;
            if (r.isUsenetWholeSet()) {
                wholeSet.insert(key, i);
            } else if (const auto it = largestFile.constFind(key);
                       it == largestFile.cend() || m_rows[it.value()].fileSize < r.fileSize) {
                largestFile.insert(key, i);
            }
        }
        // same release first, then the largest
        const auto pick = [this](const QList<size_t>& rows, const QString& key, size_t self) -> std::optional<size_t> {
            std::optional<size_t> best;
            const auto rank = [&](size_t i) {
                return std::pair{m_rows[i].usenetReleaseKey() == key, m_rows[i].fileSize};
            };
            for (const size_t i : rows)
                if (i != self && (!best || rank(*best) < rank(i)))
                    best = i;
            return best;
        };

        QHash<size_t, size_t> ownerOf;   // PAR2 row → owner row
        for (size_t i = 0; i < m_rows.size(); ++i) {
            const SearchResultRow& p = m_rows[i];
            if (!p.isUsenet() || p.isUsenetWholeSet() || !isParName(p.fileName))
                continue;
            const QString base = parBase(p.fileName);
            const QString key = p.usenetReleaseKey();
            std::optional<size_t> owner = pick(byStem.value(base), key, i);
            if (!owner && !key.isEmpty() && wholeSet.contains(key))
                owner = wholeSet.value(key);
            if (!owner && !key.isEmpty() && largestFile.contains(key))
                owner = largestFile.value(key);
            if (!owner && !isParIndex(p.fileName))
                owner = pick(parIndexByBase.value(base), key, i);
            if (owner)
                ownerOf.insert(i, *owner);
        }
        // only one level: an index PAR2 that went under a file takes its volumes along
        for (auto it = ownerOf.begin(); it != ownerOf.end(); ++it) {
            if (const auto up = ownerOf.constFind(it.value()); up != ownerOf.cend())
                it.value() = up.value();
        }
        for (size_t i = 0; i < m_rows.size(); ++i)   // row order, not hash order
            if (const auto it = ownerOf.constFind(i); it != ownerOf.cend())
                groups[m_rows[it.value()].uid].append(m_rows[i].uid);
    }
    return groups;
}

SearchResultsModel::LinkGroups SearchResultsModel::torrentGroups() const
{
    LinkGroups groups;
    if (!thePrefs.showExtControls())
        return groups;
    // a torrent merged into another row is no parent: one level only
    QHash<QString, quintptr> torrents;   // release key → the torrent's own row
    for (const SearchResultRow& r : m_rows)
        if (r.isTorrent() && !r.isMetaFileRow() && !m_merged.contains(r.uid))
            if (const QString key = r.metaReleaseKey(); !key.isEmpty())
                torrents.insert(key, r.uid);
    if (torrents.isEmpty())
        return groups;
    for (const SearchResultRow& r : m_rows) {
        if (!r.isTorrent() || !r.isMetaFileRow() || m_merged.contains(r.uid))
            continue;
        if (const auto it = torrents.constFind(r.metaReleaseKey()); it != torrents.cend())
            groups[it.value()].append(r.uid);
    }
    return groups;
}

void SearchResultsModel::updateLinks()
{
    // PAR2 owners are Usenet rows, files' are torrents, twins' are eD2K or ed3k: never one row for two
    LinkGroups groups = parGroups();
    groups.insert(torrentGroups());
    groups.insert(m_twins);

    // owners gone with their rows: their child rows went with them
    bool ownerRemoved = false;   // its linked rows are listed on their own again
    for (auto it = m_links.begin(); it != m_links.end();) {
        if (rowOfUid(it.key()) < 0) {
            it = m_links.erase(it);
            ownerRemoved = true;
        } else {
            ++it;
        }
    }
    if (!ownerRemoved && groups == m_links)
        return;

    QSet<quintptr> owners;
    for (auto it = m_links.cbegin(); it != m_links.cend(); ++it)
        owners.insert(it.key());
    for (auto it = groups.cbegin(); it != groups.cend(); ++it)
        owners.insert(it.key());
    for (const quintptr owner : std::as_const(owners)) {
        const int row = rowOfUid(owner);
        const QList<quintptr> fresh = groups.value(owner);
        QList<quintptr> kids = m_links.value(owner);
        if (kids == fresh)
            continue;
        const QModelIndex parentIdx = index(row, 0);
        const int names = static_cast<int>(m_rows[static_cast<size_t>(row)].children.size());
        // kept ones stay where they are, so a selected child stays selected
        for (int k = static_cast<int>(kids.size()) - 1; k >= 0; --k) {
            if (fresh.contains(kids[k]))
                continue;
            beginRemoveRows(parentIdx, names + k, names + k);
            kids.removeAt(k);
            m_links[owner] = kids;
            endRemoveRows();
        }
        QList<quintptr> added;
        for (const quintptr uid : fresh)
            if (!kids.contains(uid))
                added.append(uid);
        if (!added.isEmpty()) {
            const int first = names + static_cast<int>(kids.size());
            beginInsertRows(parentIdx, first, first + static_cast<int>(added.size()) - 1);
            m_links[owner] = kids + added;
            endInsertRows();
        }
        if (m_links.value(owner).isEmpty())
            m_links.remove(owner);
    }

    QHash<quintptr, quintptr> linkOwner;
    for (auto it = m_links.cbegin(); it != m_links.cend(); ++it)
        for (const quintptr uid : it.value())
            linkOwner.insert(uid, it.key());
    if (linkOwner != m_linkOwner) {
        m_linkOwner = std::move(linkOwner);
        emit linksChanged();
    }
}

QModelIndex SearchResultsModel::linkChildIndex(quintptr uid, int column) const
{
    const auto owner = m_linkOwner.constFind(uid);
    if (owner == m_linkOwner.cend())
        return {};
    const int row = rowOfUid(owner.value());
    const qsizetype k = m_links.value(owner.value()).indexOf(uid);
    if (row < 0 || k < 0)
        return {};
    const int names = static_cast<int>(m_rows[static_cast<size_t>(row)].children.size());
    return createIndex(names + static_cast<int>(k), column, owner.value());
}

/// MFC GetSearchItemColor: a part file in PS_PAUSED.
bool SearchResultsModel::isDownloadPaused(const SearchResultRow& r) const
{
    if (r.knownType != 2 || !m_isPaused)   // 2 = Downloading
        return false;
    return m_isPaused(r.isEd3k() ? r.ed3kRoot : r.hash);
}

} // namespace eMule
