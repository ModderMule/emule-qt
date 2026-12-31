/// @file HosterPanel.cpp
/// @brief The Hoster tab — implementation.

#include "pch.h"
#include "panels/HosterPanel.h"
#include "panels/Ed3kProxyCacheView.h"
#include "dialogs/AddLinksDialog.h"
#include "dialogs/ArchiveContentsDialog.h"
#include "dialogs/FitDialog.h"
#include "utils/AsyncMessageBox.h"
#include "utils/FileDialogs.h"
#include "utils/Log.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "controls/ActionSidebar.h"
#include "controls/CategoryTabBar.h"
#include "controls/FilterEdit.h"
#include "prefs/CategoryView.h"
#include "controls/ElidedLabel.h"
#include "controls/HighSpeedCreditsLabel.h"
#include "controls/StatusFilterBar.h"
#include "controls/TorrentListModel.h"
#include "controls/TorrentProgressDelegate.h"
#include "dialogs/HosterProxyDialog.h"
#include "dialogs/HosterPuzzleDialog.h"
#include "dialogs/MediaInfoDialog.h"
#include "utils/HosterLinkPrivacy.h"
#include "panels/LinkGrabberPanel.h"
#include "panels/HosterUploadsPanel.h"
#include "panels/HosterPriority.h"
#include "utils/ClientIcons.h"
#include "utils/Clipboard.h"
#include "utils/ContainerDrop.h"
#include "utils/CountryFlags.h"
#include "utils/FileMissingNotice.h"
#include "utils/FileTypeIcons.h"
#include "utils/HosterHostsDelegate.h"
#include "utils/HosterIcons.h"
#include "utils/ListActivation.h"
#include "utils/MenuUtils.h"
#include "utils/ModalHost.h"
#include "utils/OtherFunctions.h"
#include "utils/PanelPoller.h"
#include "utils/PreviewLauncher.h"
#include "utils/MoveDownloadsAction.h"
#include "prefs/Preferences.h"
#include "utils/StringUtils.h"
#include "utils/ViewSelection.h"
#include "IpcMessage.h"
#include "app/SkinIcons.h"
#include "utils/ArgStr.h"
#include "utils/AddedOrderColumn.h"

#include <QAction>
#include <QApplication>
#include <QCborArray>
#include <QPointer>
#include <QSet>
#include <QCheckBox>
#include <QClipboard>
#include <QElapsedTimer>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDragEnterEvent>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPainter>
#include <QRegularExpression>
#include <QPushButton>
#include <QTabBar>
#include <QTabWidget>
#include <QTreeWidget>
#include <QUrl>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Column { ColName, ColSize, ColProgress, ColSpeed, ColHoster, ColStatus, ColSource, ColNumber, ColRemaining, ColPriority,
              ColCategory, ColCount };   // append only: saved layouts

/// ColName data: the item id (0 on a package row) and the package id of a package row
constexpr int kItemIdRole = Qt::UserRole + 1;
constexpr int kPackageIdRole = Qt::UserRole + 2;
/// ColName data of an ed3k source row (its kItemIdRole: its item's, it acts for it): the source key
constexpr int kSourceKeyRole = Qt::UserRole + 3;
/// ColHoster: the host its favicon and flag show
constexpr int kHostRole = Qt::UserRole + 4;
/// ColHoster of a package row: every host of its items (two or more: HosterHostsDelegate draws them)
constexpr int kHostsRole = Qt::UserRole + 5;
/// ColName: fetched for an ed3k node (hoster proxy), read-only; on its package row too
constexpr int kServedRole = Qt::UserRole + 6;
/// Proxy cache rows (GetProxyCache): read-only items, past the daemon's served ids (1 << 40 on)
constexpr qint64 kCacheBase = qint64(1) << 41;
/// The "Proxy downloads" row over all proxy rows and node packages; the largest package id
constexpr qint64 kProxyRoot = kCacheBase;
/// buckets of a hoster progress bar
constexpr int kBarBuckets = 128;

// Ed3kHosterJoin::State
constexpr int kStateDownloading = 5;
constexpr int kStatePaused = 7;
constexpr int kStateComplete = 8;
constexpr int kStateGone = 9;
constexpr int kStateFailed = 12;
/// a container sent to the core; DLCs are a few KiB (the core's cap)
constexpr qint64 kMaxContainerBytes = 4 * 1024 * 1024;
/// Ed3kHosterJoin::Reason
constexpr int kReasonHosterQuota = 9;
constexpr int kReasonFolder = 22;
constexpr int kReasonUnpacking = 31;
constexpr int kReasonUnpacked = 32;
constexpr int kReasonUnpackFailed = 33;
constexpr int kReasonUnpackPassword = 34;

/// The Priority cell: text and icon of @p own, nothing at Default; sorted by @p effective.
void setPriorityCell(QTreeWidgetItem* row, int own, int effective, const QString& tip = {})
{
    gui::setHosterPriorityCell(row, ColPriority, own, effective, tip);
}

/// The folder of its files that is not available (disk unplugged); empty: all there.
QString missingFolder(const HosterItem& it)
{
    return it.missing;
}

/// Its state for bars, sums and filters: without its files it is neither complete nor waiting.
int shownState(const HosterItem& it)
{
    return missingFolder(it).isEmpty() ? it.state : kStateFailed;
}

/// Red bar: won't download by itself. A quota ends, so it stays blue (older cores failed it).
bool barFailed(int state, qint64 reason)
{
    return state > kStateComplete && !(state == kStateFailed && reason == kReasonHosterQuota);
}

/// @p it can stream to a player: bytes are coming, and a muxed stream download (HLS/DASH)
/// without peers' blocks only once complete
bool previewable(const HosterItem& it)
{
    const auto state = shownState(it);
    if (state == kStateGone || state == kStateFailed)
        return false;
    return state == kStateComplete || !it.muxed
           || it.verified;
}

/// A proxy row (a node's link, or a cached blob) nobody asks for: not paused, nothing to resume.
bool servedIdle(const HosterItem& it)
{
    return it.served && it.state == kStatePaused;
}

/// The filter row's buttons. Persisted in UiState: append only.
enum Filter : int { FilterAll, FilterDownloading, FilterComplete, FilterPaused, FilterActive, FilterError, FilterCount };

QStringList filterNames()
{
    return {HosterPanel::tr("All"),    HosterPanel::tr("Downloading"), HosterPanel::tr("Complete"),
            HosterPanel::tr("Paused"), HosterPanel::tr("Active"),      HosterPanel::tr("Error")};
}

/// Whether item @p it belongs to filter @p filter; Error matches what Retry would act on.
bool matchesFilter(const HosterItem& it, int filter)
{
    const auto state = shownState(it);
    const auto reason = it.reason;
    switch (filter) {
    case FilterAll:
        return true;
    case FilterDownloading:   // resolving, queued, waiting, puzzle too: not done yet
        return state < kStatePaused;
    case FilterComplete:
        return state == kStateComplete;
    case FilterPaused:
        return state == kStatePaused && !servedIdle(it);
    case FilterActive:
        return it.speed > 0;
    case FilterError:
        return state > kStateComplete
            || (state == kStateComplete && (reason == kReasonUnpackFailed || reason == kReasonUnpackPassword));
    default:
        return false;
    }
}

/// Ed3kHosterJoin::State, worded here: IPC carries no localized text.
QString stateText(int state)
{
    switch (state) {
    case 0: return HosterPanel::tr("Finding a resolver");
    case 1: return HosterPanel::tr("Looking up in ed3k");
    case 2: return HosterPanel::tr("Checking");
    case 3: return HosterPanel::tr("Queued");
    case 4: return HosterPanel::tr("Waiting");
    case 5: return HosterPanel::tr("Downloading");
    case 6: return HosterPanel::tr("Puzzle");
    case 7: return HosterPanel::tr("Paused");
    case 8: return HosterPanel::tr("Complete");
    case 9: return HosterPanel::tr("File removed");
    case 10: return HosterPanel::tr("Needs you");
    case 11: return HosterPanel::tr("No resolver");
    case 12: return HosterPanel::tr("Failed");
    default: return {};
    }
}

/// Ed3kProxy::ServedState of a link fetched for an ed3k node
QString servedStateText(int state)
{
    switch (state) {
    case 0: return HosterPanel::tr("Checking");
    case 1: return HosterPanel::tr("Fetching for the node");
    case 2: return HosterPanel::tr("Waiting for the node");
    case 3: return HosterPanel::tr("Complete");
    case 4: return HosterPanel::tr("Node stopped asking");
    case 5: return HosterPanel::tr("Partial, nobody asking");
    case 6: return HosterPanel::tr("Nothing fetched, nobody asking");
    default: return {};
    }
}

/// Status of a proxy row: why its last fetch failed, else where it stands
QString servedStatusText(const HosterItem& it)
{
    const QString error = Ed3kProxyCacheView::fetchErrorText(it.servedError);
    return error.isEmpty() ? servedStateText(it.servedState)
                           : HosterPanel::tr("Failed") + QStringLiteral(": ") + error;
}

/// Reason::HosterStep: what the resolver does before bytes flow
QString stepText(const QString& step)
{
    if (step == u"link")
        return HosterPanel::tr("Opening the link");
    if (step == u"hoster")
        return HosterPanel::tr("Talking to the hoster");
    if (step == u"hosterAccount")
        return HosterPanel::tr("Logging in, talking to the hoster");
    if (step == u"puzzle")
        return HosterPanel::tr("Solving a captcha");
    if (step == u"ffmpeg")
        return HosterPanel::tr("Getting ffmpeg for the stream");
    if (step == u"connect")
        return HosterPanel::tr("Connecting for the transfer");
    return step;
}

/// Ed3kHosterJoin::Reason; @p arg is technical and shown as it is.
QString reasonText(int reason, const QString& arg)
{
    switch (reason) {
    case 1: return HosterPanel::tr("Waiting for the ed3k node");
    case 2: return HosterPanel::tr("This build has no hoster resolver");
    case 3: return HosterPanel::tr("The resolver is not ready: %1").arg(arg);
    case 4: return HosterPanel::tr("No resolver plugin for %1").arg(arg);
    case 5: return HosterPanel::tr("Downloads from hosters are off (Options, ed3k, Hoster)");
    case 6: return HosterPanel::tr("The link was refused (%1)").arg(arg);
    case 7: return HosterPanel::tr("Busy");
    case 8: return HosterPanel::tr("Hoster timer");
    case 9: return HosterPanel::tr("Hoster quota");
    case 10: return HosterPanel::tr("Hoster busy");
    case 11: return HosterPanel::tr("The hoster wants a login (Options, ed3k, Hoster)");
    case 12: return HosterPanel::tr("The hoster wants a puzzle this resolver cannot show");
    case 13: return HosterPanel::tr("A puzzle, a login or a quota stands in the way");
    case 14: return HosterPanel::tr("The hoster ended the transfer early");
    case 15: return HosterPanel::tr("The hoster says the file was removed");
    case 16: return HosterPanel::tr("The hoster's file is not the one ed3k knows");
    case 17: return HosterPanel::tr("The hoster's file has another size");
    case 18: return HosterPanel::tr("Transfer failed");
    case 19: return HosterPanel::tr("Resolver error: %1").arg(arg);
    case 20: return HosterPanel::tr("Cannot write the file: %1").arg(arg);
    case 21: return HosterPanel::tr("Cannot move the file to %1").arg(arg);
    case 22: return HosterPanel::tr("Folder: %n link(s)", nullptr, arg.toInt());
    case 23: return HosterPanel::tr("From a link a peer named (%1)").arg(arg);
    case 24: return HosterPanel::tr("The hoster link is offline, no longer published");
    case 25: return stepText(arg);
    case 26: return HosterPanel::tr("Puzzle skipped (Retry asks again)");
    case 27: return HosterPanel::tr("The hoster refused the puzzle answer (Retry asks again)");
    case 28: return HosterPanel::tr("Puzzles of %1 are skipped (Retry asks again)").arg(arg);
    case 29: return HosterPanel::tr("The hoster wants a puzzle; puzzles are off (Options, ed3k, Hoster)");
    case 30: return HosterPanel::tr("Waiting for the other parts to extract");
    case 31: return HosterPanel::tr("Extracting %1%").arg(arg);
    case 32: return HosterPanel::tr("Extracted to %1").arg(arg);
    case 33: return HosterPanel::tr("Extraction failed: %1 (Retry tries again)").arg(arg);
    case 34: return HosterPanel::tr("The archive needs a password (Set Password…)");
    case 35: return HosterPanel::tr("Checking the file against the hoster's %1").arg(arg.toUpper());
    case 36: return HosterPanel::tr("The file does not match the hoster's %1, dropped (Retry downloads it again)").arg(arg.toUpper());
    case 37: return HosterPanel::tr("%1 is a local or private address, not downloaded").arg(arg);
    case 38: return HosterPanel::tr("%1 could not download it, trying another way").arg(arg);
    case 39: return HosterPanel::tr("via %1").arg(arg);
    // hoster proxies (proxy.md)
    case 40: return HosterPanel::tr("Looking for credit proxies of this hoster");
    case 41: return HosterPanel::tr("No premium uploader found for this hoster, tried again");
    case 42: return HosterPanel::tr("Credit proxies ask more than your limit (from %1 per MiB)").arg(HosterProxyDialog::creditsText(arg.toLongLong()));
    case 43:
        return arg == u"balance" ? HosterPanel::tr("Not enough credits for a credit proxy")
             : arg == u"unread"  ? HosterPanel::tr("Waiting for the credit balance")
                                 : HosterPanel::tr("Credit proxies are paid with credits, which are off (Options, ed3k, Credits)");
    case 44: return HosterPanel::tr("Not through credit proxies while hiding");
    case 45: return HosterPanel::tr("Credit proxies check the link");
    case 46: return HosterPanel::tr("Queued at a credit proxy, position %1").arg(arg);
    case 47: return HosterPanel::tr("via %n credit proxies", nullptr, arg.toInt());
    case 48: return HosterPanel::tr("The credit proxies' budget of the day is used up");
    case 49: return HosterPanel::tr("Your daily limit for credit proxies is reached");
    case 50: return HosterPanel::tr("Only one credit proxy and nothing to compare it with: files over %1 are not downloaded").arg(formatByteSize(arg.toLongLong()));
    case 51: return HosterPanel::tr("Two credit proxies sent different bytes, waiting for a third");
    case 52: return HosterPanel::tr("Looking for proof that this is the hoster's file");
    case 53: return HosterPanel::tr("The hoster replaced the file meanwhile (Retry starts over and pays again)");
    case 54: return HosterPanel::tr("Credit proxy download is off (Options, ed3k, Hoster)");
    case 55: return HosterPanel::tr("Credit proxy download paused: the credit ledger cannot be reached");
    case 56: return HosterPanel::tr("The credit proxy can't be reached, tried again");
    case 57: return HosterPanel::tr("Hashing the part already downloaded: %1%").arg(arg);
    case 58: return HosterPanel::tr("The hoster link no longer works, downloading from ed3k users only. The hoster can't confirm the file");
    default: return {};
    }
}

/// The folder "Open folder" shows: where an archive was extracted to, else the file's.
QString folderOf(const HosterItem& it)
{
    if (it.reason == kReasonUnpacked)
        if (const QString dir = it.reasonArg; !dir.isEmpty())
            return dir;
    return QFileInfo(it.file()).absolutePath();
}

/// What "Open folder" needs on disk: the extracted folder (its archives may be gone), else the file
QString openTargetOf(const HosterItem& it)
{
    return it.reason == kReasonUnpacked ? folderOf(it) : it.file();
}

/// Sorts numbers by the value kept in UserRole, text otherwise.
/// Keeps the roles every row sets in fields: QTreeWidgetItem holds each as a 40-byte entry of a
/// list per column, over 2 KB a row. Any other role goes to it.
class HosterRow : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;

    QVariant data(int column, int role) const override
    {
        if (column < 0 || column >= ColCount)
            return QTreeWidgetItem::data(column, role);
        switch (role) {
        case Qt::DisplayRole:
        case Qt::EditRole:
            return m_text[std::size_t(column)];
        case Qt::ToolTipRole:
            if (const QString* tip = tipOf(*this, column))
                return tip->isEmpty() ? QVariant() : QVariant(*tip);
            break;
        case Qt::DecorationRole:
            if (const QIcon* icon = iconOf(*this, column))
                return icon->isNull() ? QVariant() : QVariant(*icon);
            break;
        case Qt::UserRole:
            if (const double* v = numberOf(*this, column))
                return std::isnan(*v) ? QVariant() : QVariant(*v);
            break;
        default:
            if (column == ColName) {
                if (role == kItemIdRole)
                    return m_id;
                if (role == kServedRole)
                    return m_served;
            } else if (column == ColProgress && m_hasBar) {
                switch (role) {
                case kTorrentBarRole:         return m_bar;
                case kTorrentBarPercentRole:  return m_percent;
                case kTorrentBarCompleteRole: return m_complete;
                case kTorrentBarPausedRole:   return m_paused;
                case kTorrentBarSourcesRole:  return m_sources;
                case kTorrentBarMoveRole:     return std::isnan(m_move) ? QVariant() : QVariant(m_move);
                default: break;
                }
            } else if (column == ColHoster && role == kHostRole) {
                return m_host;
            }
            break;
        }
        return QTreeWidgetItem::data(column, role);
    }

    void setData(int column, int role, const QVariant& value) override
    {
        if (column >= 0 && column < ColCount) {
            switch (role) {
            case Qt::DisplayRole:
            case Qt::EditRole:
                return put(m_text[std::size_t(column)], shared(column, value.toString()), column, Qt::DisplayRole);
            case Qt::ToolTipRole:
                if (QString* tip = tipOf(*this, column))
                    return put(*tip, shared(column, value.toString()), column, role);
                break;
            case Qt::DecorationRole:
                if (QIcon* icon = iconOf(*this, column)) {
                    const QIcon now = value.value<QIcon>();
                    if (now.cacheKey() == icon->cacheKey())
                        return;
                    *icon = now;
                    return changed(column, role);
                }
                break;
            case Qt::UserRole:
                if (double* v = numberOf(*this, column))
                    return putNumber(*v, value, column, role);
                break;
            default:
                if (column == ColName) {
                    if (role == kItemIdRole)
                        return put(m_id, value.toLongLong(), column, role);
                    if (role == kServedRole)
                        return put(m_served, value.toBool(), column, role);
                } else if (column == ColProgress) {
                    switch (role) {
                    case kTorrentBarRole:
                        // valid from here on, even when empty: the delegate draws a bar
                        if (!std::exchange(m_hasBar, true)) {
                            m_bar = value.toByteArray();
                            return changed(column, role);
                        }
                        return put(m_bar, value.toByteArray(), column, role);
                    case kTorrentBarPercentRole:  return put(m_percent, value.toDouble(), column, role);
                    case kTorrentBarCompleteRole: return put(m_complete, value.toBool(), column, role);
                    case kTorrentBarPausedRole:   return put(m_paused, value.toBool(), column, role);
                    case kTorrentBarSourcesRole:  return put(m_sources, value.toInt(), column, role);
                    case kTorrentBarMoveRole:     return putNumber(m_move, value, column, role);
                    default: break;
                    }
                } else if (column == ColHoster && role == kHostRole) {
                    return put(m_host, value.toString(), column, role);
                }
                break;
            }
        }
        QTreeWidgetItem::setData(column, role, value);
    }

    bool operator<(const QTreeWidgetItem& other) const override
    {
        const int col = treeWidget() ? treeWidget()->sortColumn() : 0;
        const QVariant a = data(col, Qt::UserRole);
        const QVariant b = other.data(col, Qt::UserRole);
        if (a.isValid() && b.isValid())
            return a.toDouble() < b.toDouble();
        return text(col).localeAwareCompare(other.text(col)) < 0;
    }

private:
    static constexpr double kNoNumber = std::numeric_limits<double>::quiet_NaN();

    /// The field of a column's role; null: QTreeWidgetItem keeps it. @p Self: const or not.
    template<class Self>
    static auto tipOf(Self& self, int column) -> decltype(&self.m_nameTip)
    {
        switch (column) {
        case ColName:     return &self.m_nameTip;
        case ColHoster:   return &self.m_hostTip;
        case ColStatus:   return &self.m_statusTip;
        case ColSource:   return &self.m_sourceTip;
        case ColPriority: return &self.m_priorityTip;
        default:          return nullptr;
        }
    }
    template<class Self>
    static auto iconOf(Self& self, int column) -> decltype(&self.m_nameIcon)
    {
        switch (column) {
        case ColName:     return &self.m_nameIcon;
        case ColHoster:   return &self.m_hostIcon;
        case ColPriority: return &self.m_priorityIcon;
        default:          return nullptr;
        }
    }
    template<class Self>
    static auto numberOf(Self& self, int column) -> decltype(&self.m_size)
    {
        switch (column) {
        case ColSize:      return &self.m_size;
        case ColProgress:  return &self.m_progress;
        case ColSpeed:     return &self.m_speed;
        case ColRemaining: return &self.m_remaining;
        case ColPriority:  return &self.m_priority;
        case ColNumber:    return &self.m_number;
        default:           return nullptr;
        }
    }

    /// One buffer for the few words the Status, Source and Priority cells repeat.
    static QString shared(int column, const QString& s)
    {
        static StringPool pool;   // GUI thread only
        return column == ColStatus || column == ColSource || column == ColPriority ? pool.share(s) : s;
    }

    template<class T>
    void put(T& field, const T& value, int column, int role)
    {
        if (field == value)
            return;
        field = value;
        changed(column, role);
    }

    void putNumber(double& field, const QVariant& value, int column, int role)
    {
        const double now = value.isValid() ? value.toDouble() : kNoNumber;
        if (now == field || (std::isnan(now) && std::isnan(field)))
            return;
        field = now;
        changed(column, role);
    }

    /// As QTreeWidgetItem::setData: this cell only, the tree sorts again when it is of the sort column.
    void changed(int column, int role)
    {
        QTreeWidget* tree = treeWidget();
        if (!tree)
            return;
        const QModelIndex cell = tree->indexFromItem(this, column);
        const QList<int> roles = role == Qt::DisplayRole ? QList<int>{Qt::DisplayRole, Qt::EditRole} : QList<int>{role};
        emit tree->model()->dataChanged(cell, cell, roles);
    }

    std::array<QString, ColCount> m_text;
    QString m_nameTip;
    QString m_hostTip;
    QString m_statusTip;
    QString m_sourceTip;
    QString m_priorityTip;
    QString m_host;          ///< kHostRole
    QByteArray m_bar;
    QIcon m_nameIcon;
    QIcon m_hostIcon;
    QIcon m_priorityIcon;
    double m_size = kNoNumber;
    double m_progress = kNoNumber;
    double m_speed = kNoNumber;
    double m_remaining = kNoNumber;
    double m_priority = kNoNumber;
    double m_number = kNoNumber;
    double m_percent = 0;
    double m_move = kNoNumber;
    qint64 m_id = 0;
    int m_sources = 0;
    bool m_served = false;
    bool m_hasBar = false;
    bool m_complete = false;
    bool m_paused = false;
};

/// The Progress bar of files in a row, end to end: @p parts are (size, done), each done
/// from the file's start (a hoster download has no piece map).
QByteArray linearBar(const QList<std::pair<qint64, qint64>>& parts)
{
    qint64 total = 0;
    for (const auto& [size, done] : parts)
        total += std::max<qint64>(size, 0);
    if (total <= 0)
        return {};
    // most rows are done or not begun: one bar for all of them
    static const QByteArray full(kBarBuckets, '\xff');
    static const QByteArray none(kBarBuckets, '\0');
    if (std::ranges::all_of(parts, [](const auto& p) { return p.second <= 0 || p.first <= 0; }))
        return none;
    if (std::ranges::all_of(parts, [](const auto& p) { return p.second >= p.first; }))
        return full;
    QByteArray bar(kBarBuckets, '\0');
    // parts before this one end in front of the bucket: one pass over a package of thousands
    qsizetype first = 0;
    double firstOffset = 0;
    for (int b = 0; b < kBarBuckets; ++b) {
        const double from = double(total) * b / kBarBuckets;
        const double to = double(total) * (b + 1) / kBarBuckets;
        while (first < parts.size()) {
            const double next = firstOffset + double(std::max<qint64>(parts[first].first, 0));
            if (next > from)
                break;
            firstOffset = next;
            ++first;
        }
        double have = 0;
        double offset = firstOffset;
        for (qsizetype i = first; i < parts.size() && offset < to; ++i) {
            const auto& [size, done] = parts[i];
            const double end = offset + double(std::clamp<qint64>(done, 0, std::max<qint64>(size, 0)));
            have += std::max(0.0, std::min(to, end) - std::max(from, offset));
            offset += double(std::max<qint64>(size, 0));
        }
        bar[b] = char(std::clamp(int(255.0 * have / (to - from) + 0.5), 0, 255));
    }
    return bar;
}

/// The TorrentProgressDelegate roles of a row: done/size of @p parts, @p ok: not failed.
void setBar(QTreeWidgetItem* row, const QList<std::pair<qint64, qint64>>& parts, double pct, bool complete, bool paused,
            bool ok)
{
    row->setData(ColProgress, kTorrentBarRole, linearBar(parts));
    row->setData(ColProgress, kTorrentBarPercentRole, pct);
    row->setData(ColProgress, kTorrentBarCompleteRole, complete);
    row->setData(ColProgress, kTorrentBarPausedRole, paused);
    row->setData(ColProgress, kTorrentBarSourcesRole, ok ? 1 : 0);
}

/// Remaining as in Transfers: "ETA (bytes)"; blank when done, nothing is left
/// (a package whose other links are gone) or the size is unknown (@p bytesLeft < 0). Unknown ETA sorts as the longest.
void setRemaining(QTreeWidgetItem* row, bool complete, qint64 bytesLeft, qint64 speed)
{
    if (complete || bytesLeft <= 0) {
        row->setText(ColRemaining, QString());
        row->setData(ColRemaining, Qt::UserRole, complete || bytesLeft == 0 ? QVariant(qint64(0)) : QVariant());
        return;
    }
    const qint64 secs = etaSeconds(bytesLeft, speed);
    row->setText(ColRemaining, formatRemaining(secs, bytesLeft));
    row->setData(ColRemaining, Qt::UserRole, secs >= 0 ? secs : std::numeric_limits<qint64>::max());
}

} // namespace

HosterItem HosterItem::fromCbor(const QCborMap& m, StringPool& pool)
{
    const auto number = [&m](QLatin1StringView key) { return int(m.value(key).toInteger()); };
    const auto flag = [&m](QLatin1StringView key) { return m.value(key).toBool(); };
    const auto text = [&m](QLatin1StringView key) { return m.value(key).toString(); };
    HosterItem it;
    it.id = m.value(QLatin1StringView("id")).toInteger();
    it.packageId = m.value(QLatin1StringView("packageId")).toInteger();
    it.size = m.value(QLatin1StringView("size")).toInteger();
    it.done = m.value(QLatin1StringView("done")).toInteger();
    it.speed = m.value(QLatin1StringView("speed")).toInteger();
    it.waitUntil = m.value(QLatin1StringView("waitUntil")).toInteger();
    it.state = number(QLatin1StringView("state"));
    it.reason = number(QLatin1StringView("reason"));
    it.mirrorNo = number(QLatin1StringView("mirrorNo"));
    it.mirrors = number(QLatin1StringView("mirrors"));
    it.priority = number(QLatin1StringView("priority"));
    it.category = number(QLatin1StringView("category"));
    it.packagePriority = number(QLatin1StringView("packagePriority"));
    it.find = number(QLatin1StringView("find"));
    it.packageFind = number(QLatin1StringView("packageFind"));
    it.movePermille = int(m.value(QLatin1StringView("movePermille")).toInteger(-1));
    it.servedState = number(QLatin1StringView("servedState"));
    it.archivePart = flag(QLatin1StringView("archivePart"));
    it.verified = flag(QLatin1StringView("verified"));
    it.muxed = flag(QLatin1StringView("muxed"));
    it.viaProxy = flag(QLatin1StringView("viaProxy"));
    it.unverified = flag(QLatin1StringView("unverified"));
    it.hadProxy = flag(QLatin1StringView("hadProxy"));
    it.served = flag(QLatin1StringView("served"));
    it.proxyCache = flag(QLatin1StringView("proxyCache"));
    it.url = text(QLatin1StringView("url"));
    it.name = text(QLatin1StringView("name"));
    it.host = pool.share(text(QLatin1StringView("host")));
    it.package = pool.share(text(QLatin1StringView("package")));
    it.archiveSet = pool.share(text(QLatin1StringView("archiveSet")));
    it.reasonArg = pool.share(text(QLatin1StringView("reasonArg")));
    it.missing = pool.share(text(QLatin1StringView("missing")));
    it.servedError = pool.share(text(QLatin1StringView("servedError")));
    it.node = pool.share(text(QLatin1StringView("node")));
    it.nodeName = pool.share(text(QLatin1StringView("nodeName")));
    // a done file is mostly called as its row
    const QString file = text(QLatin1StringView("file"));
    const qsizetype cut = file.lastIndexOf(u'/') + 1;
    it.fileDir = pool.share(file.left(cut));
    it.fileBase = QStringView(file).sliced(cut) == it.name ? it.name : file.sliced(cut);
    return it;
}

HosterPanel::HosterPanel(QWidget* parent)
    : QWidget(parent)
{
    // Downloads | Link Grabber | Uploads, as the Kad window's tabs; one tab: no tab bar
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    m_tabs = new QTabWidget(this);
    m_tabs->setDocumentMode(true);
    outer->addWidget(m_tabs);
    // bottom bar: where proxy downloads stand | credits
    auto* bottom = new QHBoxLayout;
    bottom->setContentsMargins(0, 0, 0, 0);
    m_proxyLabel = new ElidedLabel(this);
    m_proxyLabel->setObjectName(QStringLiteral("proxyFeedback"));
    m_proxyLabel->setContentsMargins(4, 2, 4, 2);
    bottom->addWidget(m_proxyLabel, 1);
    m_creditsLabel = new HighSpeedCreditsLabel(this);
    bottom->addWidget(m_creditsLabel);
    outer->addLayout(bottom);
    auto* page = new QWidget(m_tabs);
    m_tabs->addTab(page, menuIcon("Hoster.ico"), tr("Downloads (%1)").arg(0));
    m_tabs->tabBar()->setVisible(false);
    m_grabber = new LinkGrabberPanel(this);
    m_grabber->hide();
    connect(m_grabber, &LinkGrabberPanel::countChanged, this, [this](int packages, int crawling) {
        if (const int i = m_tabs->indexOf(m_grabber); i >= 0)
            m_tabs->setTabText(i, crawling > 0 ? tr("Link Grabber (%1, crawling)").arg(packages)
                                               : tr("Link Grabber (%1)").arg(packages));
    });

    // sidebar left of the list, as on Transfers; the other tabs have their own
    auto* pageRow = new QHBoxLayout(page);
    pageRow->setContentsMargins(0, 0, 0, 0);
    pageRow->setSpacing(0);
    createSidebar();
    pageRow->addWidget(m_sidebar);
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(4, 4, 4, 4);
    pageRow->addLayout(layout, 1);

    auto* bar = new QHBoxLayout;
    auto* title = new QLabel(tr("Hoster downloads"), this);
    QFont f = title->font();
    f.setBold(true);
    title->setFont(f);
    bar->addWidget(title);
    m_statusLabel = new QLabel(this);
    bar->addWidget(m_statusLabel, 1);
    // same place as in the Link Grabber
    m_findCheck = new QCheckBox(tr("Find links on ed3k"), this);
    m_findCheck->setObjectName(QStringLiteral("hosterFindOnEd3k"));
    m_findCheck->setToolTip(tr("Asks the ed3k network for the file behind each link; a known file also comes from ed3k users. "
                               "Unfinished downloads ask again every hour. Off: no link is looked up, in the Link Grabber too."));
    m_findCheck->setChecked(m_findOnEd3k);
    connect(m_findCheck, &QCheckBox::clicked, this, &HosterPanel::sendFindOnEd3k);
    connect(m_grabber, &LinkGrabberPanel::findOnEd3kClicked, this, &HosterPanel::sendFindOnEd3k);
    bar->addWidget(m_findCheck);
    auto* addBtn = new QPushButton(menuIcon("ListAdd.ico"), tr("Add Links..."), this);
    addBtn->setToolTip(tr("Links to files at hosters, one per line"));
    bar->addWidget(addBtn);
    auto* dlcBtn = new QPushButton(menuIcon("DLC.ico"), tr("Open DLC..."), this);
    dlcBtn->setToolTip(tr("Adds the links of a link container (.dlc, .rsdf, .ccf); you can also drop one here"));
    bar->addWidget(dlcBtn);
    // #282: filter box, "Show more controls" only
    m_textFilter = new FilterEdit(this);
    m_textFilter->setFixedWidth(200);
    m_textFilter->setShown(thePrefs.showExtControls());
    bar->addWidget(m_textFilter);
    layout->addLayout(bar);
    m_filterBar = new StatusFilterBar(filterNames(), theUiState.hosterFilter(), this);
    m_filterBar->layout()->setContentsMargins(0, 0, 0, 0);
    m_filterBar->setRowOn(theUiState.showHosterStatusFilter());
    m_filter = m_filterBar->activeFilter();
    connect(m_filterBar, &StatusFilterBar::filterChanged, this, &HosterPanel::setFilter);
    // all hoster proxy rows: links fetched for nodes and the cache (Shared Files › Proxy cache), ext controls only
    auto* filterRow = new QHBoxLayout;
    filterRow->setContentsMargins(0, 0, 0, 0);
    m_filterBar->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
    filterRow->addWidget(m_filterBar);
    m_showCache = new QCheckBox(tr("Show proxy downloads"), this);
    m_showCache->setObjectName(QStringLiteral("hosterShowProxyCache"));
    m_showCache->setToolTip(tr("Files your hoster accounts fetched for ed3k nodes (hoster proxy), read only"));
    m_showCache->setChecked(theUiState.showHosterProxyCache());
    m_showCache->setVisible(thePrefs.showExtControls());
    connect(m_showCache, &QCheckBox::toggled, this, [this](bool on) {
        theUiState.setShowHosterProxyCache(on);
        applyProxyCache(m_cacheRows);
        pollProxyCache();
    });
    filterRow->addWidget(m_showCache);
    filterRow->addStretch(1);
    // category tabs here: the button row above is full at normal window widths
    m_categoryTabBar = new CategoryTabBar;
    filterRow->addWidget(m_categoryTabBar);
    filterRow->addWidget(m_categoryTabBar->listButton());
    m_categoryTabBar->setRowCounter([this](int category) { return rowsInCategory(category); });
    layout->addLayout(filterRow);
    updateFilterCounts();
    setAcceptDrops(true);

    m_tree = new ListTreeWidget(this);
    m_tree->setObjectName(QStringLiteral("hosterList"));
    m_tree->setColumnCount(ColCount);
    m_tree->setHeaderLabels({tr("File Name"), tr("Size"), tr("Progress"), tr("Speed"), tr("Hoster"), tr("Status"),
                             tr("Source"), tr("Number"), tr("Remaining"), tr("Priority"), tr("Category")});
    m_tree->headerItem()->setToolTip(ColPriority, tr("Which queued download starts first (Default: its package's)"));
    m_tree->headerItem()->setToolTip(ColNumber, tr("The order the downloads were added in"));
    m_tree->setRootIsDecorated(true);   // packages hold their items
    m_tree->setUniformRowHeights(true);
    m_tree->setSortingEnabled(true);
    m_tree->sortByColumn(ColName, Qt::AscendingOrder);
    m_sortHold.setView(m_tree);
    m_summaryTimer = new QTimer(this);
    m_summaryTimer->setSingleShot(true);
    m_summaryTimer->setInterval(0);
    connect(m_summaryTimer, &QTimer::timeout, this, &HosterPanel::updateSummaries);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    // drag the selection onto a category tab, as on Transfers
    m_tree->setDragEnabled(true);
    m_tree->setDragPayload([this] {
        QStringList ids;
        for (const qint64 id : selectedIds())
            ids << QString::number(id);
        return CategoryTabBar::rowsMime(ids);
    });
    layout->addWidget(m_tree, 1);
    const int savedColumns = theUiState.headerStateSectionCount(QStringLiteral("hosterList"));
    m_tree->bindColumns(QStringLiteral("hosterList"), {320});
    placeAddedOrderColumn(m_tree, QStringLiteral("hosterList"), ColNumber, ColStatus, savedColumns);
    // a layout saved before Remaining: put it behind Speed, as in Transfers
    if (savedColumns <= ColRemaining) {
        QHeaderView* hdr = m_tree->header();
        const int from = hdr->visualIndex(ColRemaining);
        int to = hdr->visualIndex(ColSpeed);
        if (to < from)
            ++to;
        hdr->moveSection(from, to);
        hdr->resizeSection(ColRemaining, 110);
        theUiState.captureHeaderState(hdr, QStringLiteral("hosterList"));
    }
    // After the restore: an older saved state pinned the name column to Stretch
    m_tree->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_textFilter->setIgnoredColumns({ColProgress});   // bar only
    m_textFilter->setHeader(m_tree->header());
    connect(m_textFilter, &FilterEdit::filterChanged, this, &HosterPanel::setTextFilter);
    connect(m_categoryTabBar, &CategoryTabBar::currentCategoryChanged, this, [this] {
        applyAllFilters();
        updateFilterCounts();   // the state counts are per tab
    });
    connect(m_categoryTabBar, &CategoryTabBar::categoriesReloaded, this, [this] {
        for (auto it = m_rows.cbegin(); it != m_rows.cend(); ++it)
            setCategoryCell(it.value(), itemOf(it.key()).category);
        for (const qint64 id : m_packages.keys())
            updatePackage(id);
        applyAllFilters();
        updateFilterCounts();
    });
    connect(m_categoryTabBar, &CategoryTabBar::menuRequested, this, &HosterPanel::populateCategoryMenu);
    connect(m_categoryTabBar, &CategoryTabBar::downloadsDropped, this, [this](int category, const QStringList& dropped) {
        QList<qint64> ids;
        for (const QString& id : dropped)
            ids << id.toLongLong();
        sendValue({}, {}, ids, QStringLiteral("category"), category);
    });
    m_tree->header()->setStretchLastSection(true);
    // favicon + server flag before the hoster, as in Options; every host on a package row
    CountryFlags::bindFlagColumn(m_tree, ColHoster);
    m_hostsDelegate = new HosterHostsDelegate(m_tree, [this](const QString& host) {
        HosterIcons* icons = HosterIcons::of(m_ipc);
        return icons ? icons->iconWithFlag(host) : QIcon();
    }, kHostsRole);
    m_tree->setItemDelegateForColumn(ColHoster, m_hostsDelegate);
    // a bar as the Torrents tab's
    m_tree->setItemDelegateForColumn(ColProgress, new TorrentProgressDelegate(m_tree));
    connect(CountryFlagsNotifier::instance(), &CountryFlagsNotifier::changed, this, [this] { refreshHosterIcons({}); });

    m_addAction = new QAction(menuIcon("Hoster.ico"), tr("Add hoster links..."), this);
    // Queued, also in the Tools menu: see UsenetPanel's Add NZB from URL
    connect(m_addAction, &QAction::triggered, this, [this] { promptAddLinks(); },
            Qt::QueuedConnection);
    connect(addBtn, &QPushButton::clicked, this, [this] { promptAddLinks(); });
    connect(dlcBtn, &QPushButton::clicked, this, &HosterPanel::promptOpenContainer);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &HosterPanel::showContextMenu);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, &HosterPanel::openRow);
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this, [this] {
        m_proxyNote.clear();
        updateProxyFeedback();
        updateActions();
    });

    // the Transfer list's keys
    ListKeyHandlers keys;
    keys.activate = [this](const QModelIndex& index) { openRow(m_tree->itemFromIndex(index)); };
    keys.remove = [this] { removeSelected(); };
    keys.pause = [this] { act(QStringLiteral("pause")); };
    keys.resume = [this] { act(QStringLiteral("resume")); };
    keys.copy = [this] { copyLinks(); };
    keys.paste = [this] {
        if (const QStringList links = clipboardLinks(); !links.isEmpty())
            pasteLinks(links);
    };
    keys.find = true;
    keys.expandKeys = true;
    keys.escapeDeselects = true;
    bindListKeys(m_tree, std::move(keys));
    m_sidebar->addFind(m_tree);
    updateActions();
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    // Uploads: only in builds with hoster uploads; made last, the Downloads list stays the first child
    m_uploads = new HosterUploadsPanel(this);
    m_tabs->addTab(m_uploads, menuIcon("Upload.ico"), tr("Uploads"));
    m_tabs->tabBar()->setVisible(true);
    connect(m_uploads, &HosterUploadsPanel::countChanged, this, [this](int jobs, int running) {
        if (const int i = m_tabs->indexOf(m_uploads); i >= 0)
            m_tabs->setTabText(i, running > 0 ? tr("Uploads (%1, %2 running)").arg(jobs).arg(running)
                                              : tr("Uploads (%1)").arg(jobs));
    });
#endif
}

HosterPanel::~HosterPanel() = default;

void HosterPanel::setStreamToken(const QString& token)
{
    m_streamToken = token;
    m_categoryTabBar->setStreamToken(token);   // Open Incoming Folder against a remote core
    updateActions();
}

void HosterPanel::setIpcClient(IpcClient* ipc)
{
    m_ipc = ipc;
    m_categoryTabBar->setIpcClient(ipc);
    if (!m_ipc)
        return;
    connect(m_ipc, &IpcClient::connected, this, [this] { m_categoryTabBar->requestCategories(); });
    connect(m_ipc, &IpcClient::categoriesChanged, this, [this] { m_categoryTabBar->requestCategories(); });
    if (m_ipc->isConnected())
        m_categoryTabBar->requestCategories();
    // the ed3k sources of joined items change without a push
    m_sourcePoller = new PanelPoller(this, [this] { pollSources(); });
    m_sourcePoller->setInterval(2000);
    // the cache's and the uploads' lists are pushed only while this panel is on screen
    m_sourcePoller->setOnScreenHook([this, hold = m_ipc->pushGroupHold(Ipc::PushGroupHoster)](bool on) {
        hold(on);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
        if (on)
            m_uploads->refresh();   // its tab shows the count
#endif
    });
    m_sourcePoller->setEnabled(m_ipc->isConnected());
    connect(m_ipc, &IpcClient::connected, this, [this] { m_sourcePoller->setEnabled(true); });
    connect(m_ipc, &IpcClient::disconnected, this, [this] { m_sourcePoller->setEnabled(false); });
    connect(m_ipc, &IpcClient::connected, this, &HosterPanel::refresh);
    if (HosterIcons* icons = HosterIcons::of(m_ipc)) {
        connect(icons, &HosterIcons::iconChanged, this, &HosterPanel::refreshHosterIcons);
        // after the cache's reset (connected first): asks the new core
        connect(m_ipc, &IpcClient::connected, this, [this] { refreshHosterIcons({}); });
    }
    connect(m_ipc, &IpcClient::hosterItemChanged, this, [this](const IpcMessage& msg) { upsert(HosterItem::fromCbor(msg.fieldMap(0), m_texts)); });
    connect(m_ipc, &IpcClient::hosterItemRemoved, this, [this](const IpcMessage& msg) { removeRow(msg.field(0).toInteger()); });
    connect(m_ipc, &IpcClient::hosterPuzzleAsked, this, &HosterPanel::onPuzzle);
    connect(m_ipc, &IpcClient::hosterAccountChecked, this, &HosterPanel::onAccountChecked);
    // its dialogs are modal: run them outside the IPC socket's readyRead, which Qt does not
    // emit again while inside it, so no reply (next Click'n'Load post) could arrive
    connect(m_ipc, &IpcClient::hosterLinksExpanded, this, &HosterPanel::onLinks, Qt::QueuedConnection);
    connect(m_ipc, &IpcClient::ed3kStatusChanged, this, [this](const IpcMessage& msg) { applyStatus(msg.fieldMap(0)); });
    connect(m_ipc, &IpcClient::proxyCacheChanged, this, [this](const IpcMessage& msg) {
        applyProxyCache(msg.fieldMap(0).value(QStringLiteral("rows")).toArray());
    });
    m_grabber->setIpcClient(ipc);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    m_uploads->setIpcClient(ipc);
#endif
    if (m_ipc->isConnected())
        refresh();
}

void HosterPanel::setCreditStatus(const QCborMap& credit)
{
    m_creditsLabel->setCredit(credit);
}

void HosterPanel::setCreditCounters(const QCborMap& counters)
{
    m_creditsLabel->setCounters(counters);
}

bool HosterPanel::creditsShown() const
{
    return m_creditsLabel->isShown();
}

void HosterPanel::grabLinks(const QString& text, const QString& source, bool clipboard)
{
    if (m_grabberOn) {
        m_grabber->grab(text, source, false, {}, {}, clipboard);
        return;
    }
    // the Link Grabber off: the links come back here and a dialog asks which to add
    if (!m_ipc || !m_ipc->isConnected())
        return;
    IpcMessage req(IpcMsgType::GrabLinks);
    req.append(text);
    req.append(source);
    req.append(false);
    req.append(QString());
    req.append(QCborArray{});
    req.append(true);   // ask
    req.append(clipboard);
    QPointer<HosterPanel> self(this);
    m_ipc->sendRequest(std::move(req), [self](const IpcMessage& r) {
        if (self && r.isValid() && r.fieldBool(0))
            self->m_grabTokens.insert(r.fieldMap(1).value(QStringLiteral("token")).toInteger());
    });
}

void HosterPanel::showLinkGrabber()
{
    if (const int i = m_tabs->indexOf(m_grabber); i >= 0)
        m_tabs->setCurrentIndex(i);
}

void HosterPanel::switchToSubTab(int index)
{
    if (index >= 0 && index < m_tabs->count())
        m_tabs->setCurrentIndex(index);
}

void HosterPanel::showItem(qint64 id)
{
    QTreeWidgetItem* row = m_rows.value(id);
    if (!row)
        return;
    m_tabs->setCurrentIndex(0);
    if (row->isHidden())
        setFilter(FilterAll);
    for (QTreeWidgetItem* p = row->parent(); p; p = p->parent())
        p->setExpanded(true);
    m_tree->setCurrentItem(row);
    m_tree->scrollToItem(row);
}

QUrl HosterPanel::renewUrl(const QString& host)
{
    // ToDo: affiliate links per hoster go here
    static const QRegularExpression kDomain(QStringLiteral("^[a-z0-9-]+(\\.[a-z0-9-]+)+$"));
    const QString h = host.trimmed().toLower();
    return kDomain.match(h).hasMatch() ? QUrl(QStringLiteral("https://%1/").arg(h)) : QUrl();
}

void HosterPanel::applyDisplayOptions()
{
    m_filterBar->setRowOn(theUiState.showHosterStatusFilter());
    m_textFilter->setShown(thePrefs.showExtControls());
    m_categoryTabBar->applyDisplayOptions();
    m_showCache->setVisible(thePrefs.showExtControls());
    applyProxyCache(m_cacheRows);
    pollProxyCache();
}

void HosterPanel::addLinks(const QStringList& links, const QString& package)
{
    QList<QStringList> files;
    for (const QString& link : links)
        files.append(QStringList{link});
    addLinks(files, package);
}

void HosterPanel::addLinks(const QList<QStringList>& files, const QString& package, qint64 packageId,
                           const QStringList& passwords, bool paused, const QString& destDir, bool remember)
{
    if (!m_ipc)
        return;
    IpcMessage req = addLinksRequest(files, package, packageId, passwords, paused, destDir, remember);
    if (req.field(1).toArray().isEmpty())
        return;
    m_ipc->sendRequest(std::move(req), [self = QPointer<HosterPanel>(this)](const IpcMessage& r) {
        if (self && r.isValid() && !r.fieldBool(0))
            AsyncMessageBox::warning(self, tr("Hoster links"), r.fieldMap(1).value(QStringLiteral("error")).toString());
    });
}

void HosterPanel::promptAddLinks(const QStringList& prefill)
{
    // "open all links in the Link Grabber": its own dialog (deep crawl, passwords)
    if (m_grabAll) {
        showLinkGrabber();
        m_grabber->promptAddLinks(prefill);
        return;
    }
    // nothing handed in: the clipboard's http(s) links, if any
    HosterAddLinksDialog dlg(prefill.isEmpty() ? clipboardLinks() : prefill, m_ipc, this);
    // OK waits for the core: nothing added stays in the dialog, the inputs kept for another try
    dlg.setSubmit(
        [&dlg] {
            QList<QStringList> files;
            for (const QString& link : dlg.links())
                files.append(QStringList{link});
            return addLinksRequest(files, dlg.packageName(), 0, dlg.passwords(), dlg.addPaused(), dlg.downloadDir(),
                                   true);
        },
        [](const IpcMessage& r) {
            const QString error = AddLinksDialog::replyError(r);
            return error.isEmpty() && r.fieldMap(1).value(QStringLiteral("ids")).toArray().isEmpty()
                       ? AddLinksDialog::noNewLinks()
                       : error;
        });
    dlg.exec();
}

void HosterPanel::openContainerFiles(const QStringList& paths, bool toGrabber)
{
    if (paths.isEmpty())
        return;
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Open DLC"), tr("Not connected to the eMule core."));
        return;
    }
    for (const QString& path : paths) {
        QFile f(path);
        if (f.size() > kMaxContainerBytes || !f.open(QIODevice::ReadOnly)) {
            QMessageBox::warning(this, tr("Open DLC"), tr("Cannot read %1.").arg(QDir::toNativeSeparators(path)));
            continue;
        }
        openContainerData(QFileInfo(path).fileName(), f.readAll(), toGrabber);
    }
}

void HosterPanel::openContainerData(const QString& name, const QByteArray& containerData, bool toGrabber)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Open DLC"), tr("Not connected to the eMule core."));
        return;
    }
    if (containerData.isEmpty() || containerData.size() > kMaxContainerBytes) {
        QMessageBox::warning(this, tr("Open DLC"), tr("Cannot read %1.").arg(name));
        return;
    }
    IpcMessage req(IpcMsgType::OpenHosterContainer);
    req.append(name);
    req.append(QCborValue(containerData));
    req.append(toGrabber && m_grabberOn);
    QPointer<HosterPanel> self(this);
    m_ipc->sendRequest(std::move(req), [self](const IpcMessage& r) {
        if (self && r.isValid() && !r.fieldBool(0))
            AsyncMessageBox::warning(self, tr("Open DLC"), r.fieldMap(1).value(QStringLiteral("error")).toString());
    });
}

void HosterPanel::addClickNLoad(const ClickNLoadServer::Post& post, const ClickNLoadServer::Done& done)
{
    if (!m_ipc || !m_ipc->isConnected()) {
        done(false, QStringLiteral("not connected to the eMule core"));
        return;
    }
    QPointer<HosterPanel> self(this);
    const auto answered = [self, done](const IpcMessage& r) {
        if (!r.isValid() || r.type() == IpcMsgType::Error || !r.fieldBool(0)) {
            // a refusal is a result with {error}; a request the core does not know, an Error
            done(false, r.type() == IpcMsgType::Error ? r.fieldString(1)
                                                      : r.fieldMap(1).value(QStringLiteral("error")).toString());
            return;
        }
        if (self)
            self->m_cnlTokens.insert(r.fieldMap(1).value(QStringLiteral("token")).toInteger());
        done(true, {});
    };
    if (post.kind == ClickNLoadServer::Post::Kind::Dlc) {
        IpcMessage req(IpcMsgType::OpenHosterContainer);
        req.append(QStringLiteral("clicknload.dlc"));
        req.append(QCborValue(post.crypted.toLatin1()));
        m_ipc->sendRequest(std::move(req), answered);
        return;
    }
    IpcMessage req(IpcMsgType::AddClickNLoad);
    req.append(post.urls);
    req.append(post.crypted);
    req.append(post.jk);
    req.append(post.k);
    req.append(post.package);
    req.append(QCborArray::fromStringList(post.passwords));
    req.append(post.source);
    m_ipc->sendRequest(std::move(req), answered);
}

void HosterPanel::promptOpenContainer()
{
    const QStringList paths = FileDialogs::openFiles(
        this, QStringLiteral("containerOpen"), tr("Open DLC"),
        gui::containerFileFilter() + QStringLiteral(";;") + tr("All files (*)"));
    openContainerFiles(paths);
}

bool HosterPanel::acceptContainerDrop(const QMimeData* mime, bool toGrabber)
{
    const QStringList files = gui::containerDropFiles(mime);
    if (files.isEmpty())
        return false;
    // after the drop returns: the dialogs must not run inside the drag
    QMetaObject::invokeMethod(this, [this, files, toGrabber] { openContainerFiles(files, toGrabber); },
                              Qt::QueuedConnection);
    return true;
}

void HosterPanel::promptArchivePassword(const QList<qint64>& ids)
{
    // one item per package / folder: the core gives the password to the whole group
    QMap<QString, qint64> groups;
    for (const qint64 id : ids) {
        const HosterItem it = m_items.value(id);
        if (it.id == 0)
            continue;
        const qint64 pkg = it.packageId;
        const QString key = pkg != 0 ? QStringLiteral("p%1").arg(pkg)
                                     : u'd' + QFileInfo(it.file()).absolutePath();
        if (!groups.contains(key))
            groups.insert(key, id);
    }
    if (groups.isEmpty())
        return;
    const QString key = groups.keys().join(u'|');
    if (QInputDialog* open = m_passwordAsks.value(key)) {
        open->raise();
        open->activateWindow();
        return;
    }
    QString label;
    if (groups.size() == 1) {
        const HosterItem it = m_items.value(groups.first());
        const bool pkg = it.packageId != 0;
        label = tr("Archive password for \"%1\":")
                    .arg(pkg ? it.package : it.name);
    } else {
        label = tr("Archive password for %n selected package(s):", nullptr, int(groups.size()));
    }
    auto* dlg = new QInputDialog(window());
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    // as the Usenet tab's Set Password
    dlg->setWindowTitle(tr("Set Password"));
    dlg->setLabelText(label);
    dlg->setInputMode(QInputDialog::TextInput);
    dlg->setTextEchoMode(QLineEdit::Password);
    const QList<qint64> targets = groups.values();
    connect(dlg, &QInputDialog::textValueSelected, this, [this, targets](const QString& text) {
        if (text.trimmed().isEmpty() || !m_ipc)
            return;
        // warn once, when none of them still wanted one
        auto failed = std::make_shared<int>(0);
        for (const qint64 id : targets) {
            IpcMessage req(IpcMsgType::HosterAction);
            req.append(id);
            req.append(QStringLiteral("password"));
            req.append(text);
            m_ipc->sendRequest(std::move(req), [self = QPointer<HosterPanel>(this), failed, n = int(targets.size())](const IpcMessage& r) {
                if (self && r.isValid() && !r.fieldBool(0) && ++*failed == n)
                    AsyncMessageBox::warning(self, tr("Set Password"), tr("The download no longer waits for a password."));
            });
        }
    });
    m_passwordAsks.insert(key, dlg);
    dlg->open();
}

void HosterPanel::refresh()
{
    if (!m_ipc)
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetHosterItems), [this](const IpcMessage& r) {
        if (!r.fieldBool(0))
            return;
        const QCborMap res = r.fieldMap(1);
        const auto keyOf = [](const QTreeWidgetItem* row) {
            const qint64 id = row->data(ColName, kItemIdRole).toLongLong();
            return id != 0 ? QStringLiteral("i%1%2").arg(id).arg(row->data(ColName, kSourceKeyRole).toString())
                           : QStringLiteral("p%1").arg(row->data(ColName, kPackageIdRole).toLongLong());
        };
        const ViewSelection selection = captureItemSelection(m_tree, keyOf);
        m_sortHold.hold();   // per row it sorted all rows: the GUI hung for minutes
        m_tree->clear();
        m_rows.clear();
        m_packages.clear();
        m_items.clear();
        m_servedItems.clear();
        m_bulkFill = true;
        m_bulkPackages.clear();
        for (const QCborValue& v : res.value(QStringLiteral("items")).toArray())
            upsert(HosterItem::fromCbor(v.toMap(), m_texts));
        // cleared with the rest: made again
        m_cacheIds.clear();
        m_cacheAt.clear();
        applyProxyCache(m_cacheRows);
        updateBulkPackages();
        renumber();
        m_bulkFill = false;
        restoreItemSelection(m_tree, selection, keyOf);
        updateProxyFeedback();
        updateFilterCounts();
        updateActions();
        applyStatus(QCborMap{{QStringLiteral("hoster"), res.value(QStringLiteral("status"))}});
    });
}

void HosterPanel::pollSources()
{
    if (!m_ipc || !m_ipc->isConnected() || !m_enabled)
        return;
    // fetch state and bytes of the cache move without a push
    pollProxyCache();
    IpcMessage req(IpcMsgType::GetHosterItems);
    req.append(true);
    m_ipc->sendRequest(std::move(req), [this](const IpcMessage& r) {
        if (r.fieldBool(0))
            applySources(r.fieldMap(1).value(QStringLiteral("sources")).toMap());
    });
}

void HosterPanel::applySources(const QCborMap& sources)
{
    for (auto it = m_rows.cbegin(); it != m_rows.cend(); ++it) {
        QTreeWidgetItem* row = it.value();
        QHash<QString, QTreeWidgetItem*> existing;
        for (int i = 0; i < row->childCount(); ++i)
            existing.insert(row->child(i)->data(ColName, kSourceKeyRole).toString(), row->child(i));
        for (const QCborValue& v : sources.value(it.key()).toArray()) {
            const Ed3kJobSource e = Ed3kJobSource::fromCbor(v.toMap());
            QTreeWidgetItem* child = existing.take(e.key);
            if (!child || sortedByLiveColumn())
                m_sortHold.hold();   // else the next child(i) sorts all rows, or each change moves one
            if (!child) {
                child = new HosterRow(row);
                child->setData(ColName, kItemIdRole, it.key());
                child->setData(ColName, kSourceKeyRole, e.key);
            }
            const QString tip = e.toolTip();
            child->setText(ColName, e.name);
            child->setIcon(ColName, e.icon());
            child->setToolTip(ColName, tip);
            const double pct = e.pieces > 0 ? 100.0 * e.have / e.pieces : 0.0;
            child->setText(ColProgress, e.pieces > 0 ? QStringLiteral("%1%").arg(formatPercent(pct)) : QString());
            child->setData(ColProgress, Qt::UserRole, pct);
            child->setText(ColSpeed, e.rate > 0 ? formatByteRate(double(e.rate)) : QString());
            child->setData(ColSpeed, Qt::UserRole, e.rate);
            child->setText(ColHoster, QStringLiteral("ed3k"));
            child->setText(ColStatus, e.stateText());
            child->setText(ColSource, e.addressText());
            child->setToolTip(ColSource, tip);
        }
        qDeleteAll(existing);
    }
}

void HosterPanel::upsert(const HosterItem& item)
{
    const qint64 id = item.id;
    if (id == 0)
        return;
    const bool served = item.served;
    if (served && !item.proxyCache) {
        m_servedItems[id] = item;   // kept while hidden: the switch shows it again
        if (!proxyRowsShown())
            return;
    }
    const HosterItem old = m_items.value(id);
    const qint64 oldPackage = old.packageId;
    // an extraction that just ended wanting a password asks for one (not a refresh's rows)
    const bool askPassword = m_items.contains(id)
        && old.reason != kReasonUnpackPassword
        && item.state == kStateComplete
        && item.reason == kReasonUnpackPassword;
    // the proxy download that moved last is the one the bottom bar tells about
    if (item.viaProxy && !m_bulkFill
        && (!old.viaProxy
            || old.state != item.state || old.reason != item.reason)) {
        m_proxyItem = id;
        m_proxyNote.clear();
    }
    m_items[id] = item;
    const qint64 pkg = item.packageId;
    QTreeWidgetItem* parent = nullptr;
    if (served) {
        parent = packageRow(kProxyRoot, tr("Proxy downloads"), true);
        if (pkg != 0 && pkg != kProxyRoot) {
            // a node's links: a package under it, named after the node
            QString node = item.nodeName;
            if (node.isEmpty())
                node = item.node.left(8);
            parent = packageRow(pkg, tr("Hoster proxy for %1").arg(node), true, parent);
        }
    } else if (pkg != 0) {
        parent = packageRow(pkg, item.package);
    }
    QTreeWidgetItem* row = m_rows.value(id);
    if (!row || row->parent() != parent || (sortedByLiveColumn() && old != item))
        m_sortHold.hold();
    if (!row || row->parent() != parent)
        m_renumber = true;
    if (row && row->parent() != parent) {
        // moved between packages: take it out, put it back under the new parent
        if (QTreeWidgetItem* from = row->parent())
            from->removeChild(row);
        else
            m_tree->takeTopLevelItem(m_tree->indexOfTopLevelItem(row));
        if (parent)
            parent->addChild(row);
        else
            m_tree->addTopLevelItem(row);
    }
    if (!row) {
        row = parent ? new HosterRow(parent) : new HosterRow(m_tree);
        row->setData(ColName, kItemIdRole, id);
        row->setData(ColName, kServedRole, served);
        m_rows[id] = row;
    }
    fillRow(row, item);
    applyFilter(row);
    // summed once at the end, or when the loop turns (a burst of progress pushes):
    // per item it went over all the package's items, and all items for the counts
    if (oldPackage != 0 && oldPackage != pkg)
        m_bulkPackages.insert(oldPackage);
    if (pkg != 0)
        m_bulkPackages.insert(pkg);
    if (served)
        m_bulkPackages.insert(kProxyRoot);
    if (!m_bulkFill && !m_summaryTimer->isActive())
        m_summaryTimer->start();
    if (askPassword)
        QMetaObject::invokeMethod(this, [this, id] { promptArchivePassword({id}); }, Qt::QueuedConnection);
}

const HosterItem& HosterPanel::itemOf(qint64 id) const
{
    static const HosterItem none;
    const auto it = m_items.constFind(id);
    return it != m_items.cend() ? *it : none;
}

void HosterPanel::removeRow(qint64 id)
{
    m_servedItems.remove(id);
    dropRow(id);
    if (!m_summaryTimer->isActive())
        m_summaryTimer->start();
}

void HosterPanel::dropRow(qint64 id)
{
    const HosterItem item = m_items.take(id);
    delete m_rows.take(id);
    m_renumber = true;
    if (const qint64 pkg = item.packageId; pkg != 0)
        m_bulkPackages.insert(pkg);
    if (item.served)
        m_bulkPackages.insert(kProxyRoot);
}

QTreeWidgetItem* HosterPanel::packageRow(qint64 id, const QString& name, bool proxy, QTreeWidgetItem* parent)
{
    if (QTreeWidgetItem* row = m_packages.value(id))
        return row;
    m_sortHold.hold();
    auto* row = parent ? new HosterRow(parent) : new HosterRow(m_tree);
    row->setData(ColName, kItemIdRole, 0);
    row->setData(ColName, kPackageIdRole, id);
    row->setText(ColName, name);
    static const QIcon folder = skinIcon(QStringLiteral(":/icons/FolderOpen.ico"));
    // proxy packages: the toolbar's hoster icon, not a folder
    static const QIcon hoster = skinIcon(QStringLiteral(":/icons/Hoster.ico"));
    row->setIcon(ColName, proxy ? hoster : folder);
    row->setData(ColName, kServedRole, proxy);
    row->setToolTip(ColName, name);   // starts collapsed
    m_packages[id] = row;
    return row;
}

void HosterPanel::updatePackage(qint64 id)
{
    QTreeWidgetItem* row = m_packages.value(id);
    if (!row)
        return;
    if (row->childCount() == 0) {
        delete m_packages.take(id);
        return;
    }
    // "Proxy downloads" holds files and node packages: the files of both
    QList<qint64> files;
    for (int i = 0; i < row->childCount(); ++i) {
        const QTreeWidgetItem* child = row->child(i);
        if (const qint64 itemId = child->data(ColName, kItemIdRole).toLongLong(); itemId != 0) {
            files << itemId;
            continue;
        }
        for (int j = 0; j < child->childCount(); ++j)
            files << child->child(j)->data(ColName, kItemIdRole).toLongLong();
    }
    qint64 size = 0;
    qint64 done = 0;
    qint64 speed = 0;
    int complete = 0;
    int downloading = 0;
    int paused = 0;
    int failed = 0;
    int missing = 0;
    qint64 left = 0;
    QStringList hosts;
    QList<std::pair<qint64, qint64>> parts;
    int category = -1;       // of all items, 0 when they differ
    double moveWeight = 0;   // items being moved, by size
    double moveDone = 0;
    for (const qint64 itemId : std::as_const(files)) {
        const HosterItem& it = itemOf(itemId);
        const int itemCategory = it.category;
        category = category < 0 || category == itemCategory ? itemCategory : 0;
        const qint64 itemSize = it.size;
        const int state = shownState(it);
        const bool gone = !missingFolder(it).isEmpty();
        const qint64 itemDone = gone ? 0 : state == kStateComplete ? itemSize : it.done;
        missing += gone ? 1 : 0;
        left += gone ? 0 : itemSize - itemDone;   // missing files are not downloaded again
        size += itemSize;
        done += itemDone;
        parts.append({itemSize, itemDone});
        paused += state == kStatePaused ? 1 : 0;
        failed += barFailed(state, it.reason) ? 1 : 0;
        speed += it.speed;
        complete += state == kStateComplete ? 1 : 0;
        downloading += state == kStateDownloading ? 1 : 0;
        if (const qint64 moved = it.movePermille; moved >= 0) {
            const double weight = double(std::max<qint64>(itemSize, 1));
            moveWeight += weight;
            moveDone += weight * double(moved) / 10.0;
        }
        if (const QString host = it.host;
            !host.isEmpty() && !hosts.contains(host))
            hosts << host;
    }
    const int total = int(files.size());
    const double pct = complete == total ? 100.0 : (size > 0 ? 100.0 * double(done) / double(size) : 0.0);
    row->setText(ColSize, size > 0 ? formatByteSize(size) : QString());
    row->setData(ColSize, Qt::UserRole, size);
    row->setText(ColProgress, QStringLiteral("%1%").arg(formatPercent(pct)));
    row->setData(ColProgress, Qt::UserRole, pct);
    // unfinished items all paused: muted; all failed: red
    setBar(row, parts, pct, complete == total, paused > 0 && paused + complete == total, failed + complete < total);
    // items moving: the yellow bar over what they copied so far
    row->setData(ColProgress, kTorrentBarMoveRole, moveWeight > 0 ? QVariant(moveDone / moveWeight) : QVariant());
    row->setText(ColSpeed, speed > 0 ? formatByteRate(double(speed)) : QString());
    row->setData(ColSpeed, Qt::UserRole, speed);
    setRemaining(row, complete == total, missing == total ? -1 : left, speed);
    row->setText(ColHoster, hosts.join(QStringLiteral(", ")));
    row->setData(ColHoster, kHostsRole, hosts);
    row->setToolTip(ColHoster, hosts.join(QLatin1Char('\n')));
    setHosterIcon(row, hosts.size() == 1 ? hosts.constFirst() : QString());
    // its unfinished items may not be in yet: not "Complete" while the core reads them
    QString status = complete != total ? tr("%1 of %2 complete").arg(complete).arg(total)
                     : m_loadingItems && (m_loadingAll || m_loadingPackages.contains(id))
                         ? tr("%1 complete, loading unfinished items...").arg(complete)
                                       : stateText(kStateComplete);
    if (moveWeight > 0)
        status = TorrentListModel::tr("Moving") + QStringLiteral(", ") + status;
    else if (downloading > 0 && complete < total)
        status = stateText(kStateDownloading) + QStringLiteral(", ") + status;
    if (missing > 0)
        status = tr("Files missing") + QStringLiteral(", ") + status;
    row->setText(ColStatus, status);
    row->setToolTip(ColStatus, status);
    const int pkgPrio = itemOf(files.value(0)).packagePriority;
    setPriorityCell(row, pkgPrio, pkgPrio);
    setCategoryCell(row, category);
    syncPackageVisibility(row);
}

void HosterPanel::fillRow(QTreeWidgetItem* row, const HosterItem& it)
{
    const qint64 size = it.size;
    const QString missing = missingFolder(it);
    const qint64 done = missing.isEmpty() ? it.done : 0;
    const qint64 speed = it.speed;
    const int state = shownState(it);
    const double pct = state == kStateComplete ? 100.0 : (size > 0 ? 100.0 * double(done) / double(size) : 0.0);
    QString name = it.name;
    if (name.isEmpty())
        name = it.url;
    row->setText(ColName, name);
    row->setIcon(ColName, fileTypeIconForName(name));   // as the Transfer window
    row->setToolTip(ColName, it.url);
    row->setText(ColSize, size > 0 ? formatByteSize(size) : QString());
    row->setData(ColSize, Qt::UserRole, size);
    row->setText(ColProgress, QStringLiteral("%1%").arg(formatPercent(pct)));
    row->setData(ColProgress, Qt::UserRole, pct);
    setBar(row, {{size, state == kStateComplete ? size : done}}, pct, state == kStateComplete, state == kStatePaused,
           !barFailed(state, it.reason));
    // Move to folder: the yellow bar, as Transfers
    const int movePermille = it.movePermille;
    row->setData(ColProgress, kTorrentBarMoveRole, movePermille >= 0 ? QVariant(movePermille / 10.0) : QVariant());
    row->setText(ColSpeed, speed > 0 ? formatByteRate(double(speed)) : QString());
    row->setData(ColSpeed, Qt::UserRole, speed);
    setRemaining(row, state == kStateComplete, size > 0 && missing.isEmpty() ? size - done : -1, speed);
    row->setText(ColHoster, it.host);
    setHosterIcon(row, it.host);
    const qint64 mirrorNo = it.mirrorNo;
    const qint64 mirrorCount = mirrorNo + 1 + it.mirrors;
    row->setToolTip(ColHoster, mirrorCount > 1 ? tr("Mirror %1 of %2").arg(mirrorNo + 1).arg(mirrorCount) : QString());
    QString status = movePermille >= 0 ? TorrentListModel::tr("Moving") : stateText(state);
    const QString error = reasonText(it.reason,
                                     it.reasonArg);
    if (const qint64 until = it.waitUntil; until > 0) {
        const qint64 left = (until - QDateTime::currentMSecsSinceEpoch()) / 1000;
        if (left > 0)
            status += QStringLiteral(" (%1)").arg(formatDuration(std::chrono::seconds(left)));
    }
    if (!error.isEmpty())
        status += QStringLiteral(": ") + error;
    if (it.unverified)
        status += QStringLiteral(" (%1)").arg(tr("not verified"));
    if (!missing.isEmpty())
        status = tr("Files missing: %1 is not available").arg(QDir::toNativeSeparators(missing));
    row->setText(ColStatus, status);
    row->setToolTip(ColStatus, status);
    const int prio = it.priority;
    const int pkgPrio = it.packagePriority;
    setPriorityCell(row, prio, prio != 0 ? prio : pkgPrio,
                    prio == 0 && pkgPrio != 0 ? gui::hosterPriorityFollowsTip(pkgPrio) : QString());
    setCategoryCell(row, it.category);
    const bool known = it.verified;
    if (it.proxyCache) {
        const QString served = servedStatusText(it);
        row->setText(ColStatus, served);
        row->setToolTip(ColStatus, served);
        row->setText(ColSource, tr("proxy cache"));
        row->setToolTip(ColSource, tr("In the hoster proxy cache, read only (Shared Files, Proxy cache)"));
    } else if (it.served) {
        // hoster proxy: fetched for an ed3k node, nothing to change here
        const QString served = servedStatusText(it);
        row->setText(ColStatus, served);
        row->setToolTip(ColStatus, served);
        QString node = it.nodeName;
        if (node.isEmpty())
            node = it.node.left(8);
        row->setText(ColSource, tr("hoster proxy"));
        row->setToolTip(ColSource, tr("Fetched from the hoster for the ed3k node %1, read only").arg(node));
    } else if (it.viaProxy) {
        row->setText(ColSource, known ? tr("ed3k + credit proxy") : tr("credit proxy"));
        row->setToolTip(ColSource, it.unverified
                                       ? tr("Downloaded through credit proxies and not proven to be the hoster's file: not shared")
                                   : known ? tr("Known in ed3k: every block is verified, peers help")
                                           : tr("Downloaded through credit proxies: checked against what they signed, not against the hoster"));
    } else {
        row->setText(ColSource, known ? tr("ed3k + link") : tr("link"));
        row->setToolTip(ColSource, known ? tr("Known in ed3k: every block is verified, peers help")
                                         : tr("Unknown in ed3k: checked as a whole when complete"));
    }
}

void HosterPanel::previewItem(qint64 id)
{
    const QString url = daemonHosterStreamUrl(m_ipc, id, m_streamToken);
    if (url.isEmpty()) {
        logWarning(tr("Preview not available — web server is not running or stream token not received."));
        return;
    }
    // proxy.md §7: bytes of a proxy, not proven
    const HosterItem it = m_items.value(id);
    QString name = it.name;
    if (it.viaProxy && !it.verified)
        name += QStringLiteral(" (%1)").arg(tr("not verified"));
    // moved or deleted: told, not a player failing silently
    whenStreamFound(this, url, it.name,
                    [self = QPointer<HosterPanel>(this), url, name] {
                        if (self)
                            playStreamUrl(self, url, name);
                    });
}

qint64 HosterPanel::mainVideoOf(const QList<qint64>& ids) const
{
    // extras of a release: played only when nothing else is there
    static const QRegularExpression extra(QStringLiteral(R"((^|[^a-z])(sample|trailer|teaser|preview|extras?|featurette|promo)([^a-z]|$))"),
                                          QRegularExpression::CaseInsensitiveOption);
    qint64 best = 0;
    std::pair<bool, qint64> bestKey{false, -1};   // (not an extra, size)
    for (const qint64 id : ids) {
        const HosterItem it = m_items.value(id);
        const QString name = it.name;
        if (!previewable(it) || getED2KFileTypeID(name) != ED2KFileType::Video)
            continue;
        const std::pair<bool, qint64> key{!extra.match(name).hasMatch(), it.size};
        if (best == 0 || key > bestKey) {
            best = id;
            bestKey = key;
        }
    }
    return best;
}

void HosterPanel::showContextMenu(const QPoint& pos)
{
    const QList<qint64> ids = selectedIds();
    QMenu menu(this);
    const QList<QTreeWidgetItem*> selection = m_tree->selectedItems();
    const RowActions can = rowActions(ids);
    const qint64 previewId = can.previewId;
    const bool onePackage = selection.size() == 1 && selection.first()->data(ColName, kItemIdRole).toLongLong() == 0;
    menu.setToolTipsVisible(true);   // a package's: which file plays
    QAction* preview = menu.addAction(menuIcon("Preview.ico"), tr("Pre&view"));
    preview->setEnabled(previewId != 0 && !m_streamToken.isEmpty());
    if (onePackage && previewId != 0)
        preview->setToolTip(m_items.value(previewId).name);
    menu.addSeparator();
    QAction* pause = showListKey(menu.addAction(menuIcon("Pause.ico"), tr("&Pause")), ListKey::Pause);
    QAction* resume = showListKey(menu.addAction(menuIcon("Start.ico"), tr("&Resume")), ListKey::Resume);
    // from the first link again; skipped puzzles are asked again
    QAction* retry = menu.addAction(menuIcon("Restore.ico"), tr("Retry"));
    QAction* password = menu.addAction(menuIcon("Security.ico"), tr("Set Password…"));
    const QList<ExtractSet> archives = extractable(ids);
    QAction* extract = menu.addAction(menuIcon("FileTypeArchive.ico"), tr("Extract"));
    extract->setEnabled(!archives.isEmpty());
    // JD's priority: a package row sets the package's (its items at Default follow), an item row its own
    QList<qint64> prioPackages;
    QList<qint64> prioItems;
    QSet<int> prioNow;
    gui::HosterFindNow findNow;
    for (const QTreeWidgetItem* r : selection) {
        if (r->data(ColName, kServedRole).toBool())
            continue;
        const qint64 itemId = r->data(ColName, kItemIdRole).toLongLong();
        const qint64 pkgId = r->data(ColName, kPackageIdRole).toLongLong();
        if (itemId == 0 && pkgId > 0 && pkgId < kCacheBase && r->childCount() > 0) {
            prioPackages << pkgId;
            const HosterItem first = m_items.value(r->child(0)->data(ColName, kItemIdRole).toLongLong());
            prioNow << first.packagePriority;
            findNow.add(first.packageFind, 0);
        } else if (itemId > 0 && itemId < kCacheBase && m_items.contains(itemId) && !prioItems.contains(itemId)) {
            prioItems << itemId;
            const HosterItem it = m_items.value(itemId);
            prioNow << it.priority;
            findNow.add(it.find, it.packageFind);
        }
    }
    QActionGroup* prioGroup = gui::addHosterPriorityMenu(menu, prioNow, !prioPackages.isEmpty() || !prioItems.isEmpty());
    // its own "Find links on ed3k": "Show more controls" only
    QActionGroup* findGroup = thePrefs.showExtControls()
        ? gui::addHosterFindMenu(menu, findNow, m_findOnEd3k, !prioPackages.isEmpty() || !prioItems.isEmpty()) : nullptr;
    m_categoryTabBar->addAssignMenu(&menu, [this, ids](int category) {
        sendValue({}, {}, ids, QStringLiteral("category"), category);
    }, std::ranges::any_of(ids, [this](qint64 id) { return m_items.value(id).category > 0; }))
        ->setEnabled(!ids.isEmpty());
    // hoster proxies (proxy.md): only with the switch on, or for what uses them already
    QList<qint64> proxyIds;
    QList<qint64> proxyStopIds;
    for (const qint64 id : ids) {
        const HosterItem it = m_items.value(id);
        if (it.state == kStateComplete)
            continue;
        (it.viaProxy ? proxyStopIds : proxyIds) << id;
    }
    const bool hadProxy = ids.size() == 1 && m_items.value(ids.first()).hadProxy;
    QAction* proxy = nullptr;
    QAction* proxyStop = nullptr;
    QAction* proxyDetails = nullptr;
    if (m_proxyBuy > 0 || !proxyStopIds.isEmpty() || hadProxy) {
        menu.addSeparator();
        // one entry that toggles; both only for a mixed selection
        if (proxyStopIds.isEmpty() || (m_proxyBuy > 0 && !proxyIds.isEmpty())) {
            proxy = menu.addAction(menuIcon("Hoster.ico"), tr("Enable Credit Proxy Download..."));
            proxy->setToolTip(tr("Others with a premium account fetch the file for you, paid with credits"));
            proxy->setEnabled(m_proxyBuy > 0 && !proxyIds.isEmpty());
        }
        if (!proxyStopIds.isEmpty())
            proxyStop = menu.addAction(menuIcon("Stop.ico"), tr("Disable Credit Proxy Download"));
        proxyDetails = menu.addAction(menuIcon("FileInfo.ico"), tr("Credit Proxy Details..."));
        proxyDetails->setEnabled(hadProxy);
    }
    menu.addSeparator();
    QAction* remove = showListKey(menu.addAction(menuIcon("ListRemove.ico"), tr("Remove")), ListKey::Remove);
    QAction* del = menu.addAction(menuIcon("Delete.ico"), tr("Remove and delete file"));
    menu.addSeparator();
    QAction* copy = showListKey(menu.addAction(menuIcon("Copy.ico"), tr("Copy link")), ListKey::Copy);
    QAction* folder = menu.addAction(menuIcon("FolderOpen.ico"), tr("Open folder"));
    // what the archives of the item (its package) hold, from ed3k (hoster.md §6.1)
    QAction* contents = menu.addAction(menuIcon("FileInfo.ico"), tr("Archive Contents..."));
    contents->setEnabled(ids.size() == 1);
    // codecs, languages, subtitles of what Preview plays
    QAction* media = nullptr;
    if (thePrefs.showExtControls()) {
        media = menu.addAction(menuIcon("MediaInfo.ico"), tr("Media Info..."));
        media->setEnabled(previewId != 0 && m_ipc && m_ipc->isConnected());
    }
    // #187: items to another folder (out of disk space, mostly); done files go along, and
    // the rest of a package completes there
    QAction* move = nullptr;
    if (thePrefs.showExtControls()) {
        move = menu.addAction(menuIcon("Folders.ico"), MoveDownloadsAction::menuText());
        move->setEnabled(!ids.isEmpty());
    }
    menu.addSeparator();
    QAction* add = menu.addAction(menuIcon("ListAdd.ico"), tr("Add Links..."));
    QAction* dlc = menu.addAction(menuIcon("DLC.ico"), tr("Open DLC..."));
    // straight from the clipboard, no dialog
    const QStringList pasted = clipboardLinks();
    QAction* paste = showListKey(menu.addAction(menuIcon("eD2kLinkPaste.ico"), tr("Paste links")), ListKey::Paste);
    paste->setEnabled(!pasted.isEmpty() && m_ipc && m_ipc->isConnected());
    for (QAction* a : {pause, resume, remove, del, copy, folder})
        a->setEnabled(!ids.isEmpty());
    folder->setEnabled(!can.folderDir.isEmpty());
    retry->setEnabled(can.retry);
    // an encrypted set, or a failed one (some tools say only "cannot open"); all selected
    QList<qint64> passwordIds;
    for (const qint64 id : ids) {
        const HosterItem it = m_items.value(id);
        const auto r = it.reason;
        if (it.state == kStateComplete
            && (r == kReasonUnpackPassword || r == kReasonUnpackFailed))
            passwordIds << id;
    }
    password->setEnabled(!passwordIds.isEmpty());
    pause->setEnabled(can.pause);
    resume->setEnabled(can.resume);
    // a row fetched for an ed3k node (hoster proxy): read only, the whole menu greyed
    if (can.served)
        for (QAction* a : menu.actions())
            a->setEnabled(false);
    m_sidebar->addShowAction(&menu);
    QAction* chosen = menu.exec(m_tree->viewport()->mapToGlobal(pos));
    if (chosen && chosen->actionGroup() == prioGroup)
        sendValue(prioPackages, QStringLiteral("packagePriority"), prioItems, QStringLiteral("priority"), chosen->data().toInt());
    else if (chosen && findGroup && chosen->actionGroup() == findGroup)
        sendValue(prioPackages, QStringLiteral("packageFind"), prioItems, QStringLiteral("find"), chosen->data().toInt());
    else if (chosen == preview && previewId != 0)
        previewItem(previewId);
    else if (chosen == pause)
        act(QStringLiteral("pause"));
    else if (chosen == resume)
        act(QStringLiteral("resume"));
    else if (chosen == retry)
        act(QStringLiteral("retry"));
    else if (chosen == password)
        promptArchivePassword(passwordIds);
    else if (chosen == extract)
        extractArchives(archives);
    else if (chosen && chosen == proxy)
        proxyDownload(proxyIds);
    else if (chosen && chosen == proxyStop)
        stopProxy(proxyStopIds);
    else if (chosen && chosen == proxyDetails)
        (new HosterProxyDialog(m_ipc, ids.first(), m_items.value(ids.first()).name, this))->show();
    else if (chosen == remove)
        act(QStringLiteral("remove"));
    else if (chosen == del) {
        if (QMessageBox::question(this, tr("Remove and delete file"), tr("Delete the selected files from disk?"))
            == QMessageBox::Yes)
            act(QStringLiteral("delete"));
    } else if (chosen == copy) {
        copyLinks();
    } else if (chosen && chosen == move) {
        moveToFolder();
    } else if (chosen && chosen == media) {
        (new MediaInfoDialog(m_ipc, QStringLiteral("hoster"), QString::number(previewId),
                             m_items.value(previewId).name, this))->show();
    } else if (chosen == contents && ids.size() == 1) {
        const HosterItem it = m_items.value(ids.first());
        const QString pkgName = it.package;
        const QString title = pkgName.isEmpty() ? it.name : pkgName;
        auto* dlg = new ArchiveContentsDialog(m_ipc, title, QStringLiteral("roots"),
                                              QCborMap{{QStringLiteral("hosterPackage"), it.packageId},
                                                       {QStringLiteral("hosterItem"), ids.first()}},
                                              title, this);
        dlg->show();
    } else if (chosen == folder && !can.folderDir.isEmpty()) {
        openFolderOf(can.folderNeeds, can.folderDir, {});
    } else if (chosen == add) {
        promptAddLinks();
    } else if (chosen == dlc) {
        promptOpenContainer();
    } else if (chosen == paste) {
        pasteLinks(pasted);
    }
}

QList<HosterPanel::ExtractSet> HosterPanel::extractable(const QList<qint64>& ids) const
{
    struct Set {
        ExtractSet out;
        int items = 0;
        bool chosen = false;
        bool ready = true;
        bool split = false;
    };
    const QSet<qint64> wanted(ids.cbegin(), ids.cend());
    QSet<qint64> packages;
    for (const qint64 id : ids)
        packages.insert(m_items.value(id).packageId);
    QMap<std::pair<qint64, QString>, Set> sets;
    QSet<qint64> unfinished;   // packages
    QHash<qint64, int> setsOf;
    for (auto i = m_items.cbegin(); i != m_items.cend(); ++i) {
        const HosterItem& it = i.value();
        const qint64 pkg = it.packageId;
        if (!packages.contains(pkg) || it.served)
            continue;
        const bool done = shownState(it) == kStateComplete && it.movePermille < 0;
        if (!done)
            unfinished.insert(pkg);
        const QString key = it.archiveSet;
        if (key.isEmpty())
            continue;
        if (!sets.contains({pkg, key}))
            ++setsOf[pkg];
        Set& s = sets[{pkg, key}];
        ++s.items;
        const auto reason = it.reason;
        s.ready = s.ready && done && reason != kReasonUnpacking;
        s.split = s.split || it.archivePart;
        if (wanted.contains(i.key())) {
            s.chosen = true;
            s.out.id = i.key();
        }
        if (reason == kReasonUnpacked)
            s.out.extracted = it.reasonArg;
    }
    QList<ExtractSet> out;
    for (auto s = sets.cbegin(); s != sets.cend(); ++s) {
        const qint64 pkg = s.key().first;
        const bool allowed = pkg == 0 ? s->items == 1 && !s->split : !unfinished.contains(pkg) || setsOf.value(pkg) > 1;
        if (s->chosen && s->ready && allowed)
            out << s->out;
    }
    return out;
}

void HosterPanel::extractArchives(const QList<ExtractSet>& sets)
{
    QCborArray all;
    QCborArray fresh;   // not extracted yet
    QString folder;
    for (const ExtractSet& s : sets) {
        all.append(s.id);
        if (s.extracted.isEmpty())
            fresh.append(s.id);
        else
            folder = s.extracted;
    }
    const auto done = int(all.size() - fresh.size());
    bool overwrite = false;
    if (done > 0) {
        QString text = done == 1 ? tr("Already extracted to %1.\n\nExtract again and overwrite the files there?").arg(QDir::toNativeSeparators(folder))
                                 : tr("%n archive(s) are already extracted.\n\nExtract again and overwrite their files?", nullptr, done);
        QMessageBox::StandardButtons buttons = QMessageBox::Yes | QMessageBox::No;
        if (!fresh.isEmpty()) {
            text += QStringLiteral("\n\n") + tr("No extracts only the others.");
            buttons |= QMessageBox::Cancel;
        }
        const auto answer = QMessageBox::question(this, tr("Extract"), text, buttons, QMessageBox::No);
        overwrite = answer == QMessageBox::Yes;
        if (!overwrite && (answer != QMessageBox::No || fresh.isEmpty()))
            return;
    }
    if (!m_ipc)
        return;
    const auto send = [this](const QCborArray& ids, bool replace) {
        if (ids.isEmpty())
            return;
        IpcMessage req(IpcMsgType::HosterAction);
        req.append(ids);
        req.append(QStringLiteral("extract"));
        req.append(replace);
        m_ipc->sendRequest(std::move(req), [self = QPointer<HosterPanel>(this)](const IpcMessage& r) {
            const QString why = r.isValid() && r.fieldBool(0) ? r.fieldMap(1).value(QStringLiteral("error")).toString() : QString();
            if (self && !why.isEmpty())
                AsyncMessageBox::warning(self, tr("Extract"), tr("Extraction failed: %1").arg(why));
        });
    };
    // only what was extracted before replaces files; a first extraction gives a taken name " (n)"
    QCborArray again;
    if (overwrite)
        for (const ExtractSet& s : sets)
            if (!s.extracted.isEmpty())
                again.append(s.id);
    send(fresh, false);
    send(again, true);
}

void HosterPanel::act(const QString& op)
{
    if (!m_ipc)
        return;
    sendOp(selectedIds(), op);
}

void HosterPanel::sendOp(const QList<qint64>& ids, const QString& op)
{
    if (!m_ipc || ids.isEmpty())
        return;
    // one request for all: per item, a package of thousands took minutes, queued ones started meanwhile
    QCborArray list;
    for (const qint64 id : ids)
        list.append(id);
    IpcMessage req(IpcMsgType::HosterAction);
    req.append(list);
    req.append(op);
    m_ipc->sendRequest(std::move(req));
}

void HosterPanel::sendValue(const QList<qint64>& packages, const QString& packageOp, const QList<qint64>& items,
                            const QString& itemOp, int value)
{
    if (!m_ipc)
        return;
    const auto send = [this, value](const QList<qint64>& ids, const QString& op) {
        if (ids.isEmpty())
            return;
        QCborArray list;
        for (const qint64 id : ids)
            list.append(id);
        IpcMessage req(IpcMsgType::HosterAction);
        req.append(list);
        req.append(op);
        req.append(qint64(value));
        m_ipc->sendRequest(std::move(req));
    };
    send(packages, packageOp);
    send(items, itemOp);
}

void HosterPanel::proxyDownload(const QList<qint64>& ids)
{
    if (ids.isEmpty() || !m_ipc)
        return;
    bool lost = false;
    bool hasPrivate = false;
    for (const qint64 id : ids) {
        const HosterItem it = m_items.value(id);
        lost = lost || (it.done > 0 && !it.verified);
        hasPrivate = hasPrivate || linkLooksPrivate(it.url);
    }
    QString text = tr("The proxy learns the link and your address. Continue?");
    if (lost)
        text += QStringLiteral("\n\n") + tr("What was downloaded so far is thrown away.");
    if (hasPrivate)
        text += QStringLiteral("\n\n") + tr("The link may carry your login or session.");
    QMessageBox box(hasPrivate ? QMessageBox::Warning : QMessageBox::Question, tr("Enable Credit Proxy Download"), text,
                    QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::Yes);
    if (box.exec() != QMessageBox::Yes)
        return;
    m_proxyNote.clear();
    for (const qint64 id : ids)
        sendAction(id, QStringLiteral("proxy"), tr("Enable Credit Proxy Download"));
}

void HosterPanel::stopProxy(const QList<qint64>& ids)
{
    const bool lost = std::ranges::any_of(ids, [this](qint64 id) {
        const HosterItem it = m_items.value(id);
        return it.done > 0 && !it.verified;
    });
    if (lost
        && QMessageBox::question(this, tr("Disable Credit Proxy Download"),
                                 tr("The link is downloaded from the hoster again. What came through the proxies and is not verified is thrown away.\n\nContinue?"))
               != QMessageBox::Yes)
        return;
    for (const qint64 id : ids)
        sendAction(id, QStringLiteral("proxyStop"), tr("Disable Credit Proxy Download"));
}

void HosterPanel::sendAction(qint64 id, const QString& op, const QString& title)
{
    if (!m_ipc)
        return;
    IpcMessage req(IpcMsgType::HosterAction);
    req.append(id);
    req.append(op);
    m_ipc->sendRequest(std::move(req), [self = QPointer<HosterPanel>(this), title](const IpcMessage& msg) {
        if (!self || title.isEmpty() || msg.fieldBool(0))
            return;
        // the proxy actions: why not, also in the bottom bar
        self->m_proxyNote = QStringLiteral("%1: %2").arg(title, msg.fieldMap(1).value(QStringLiteral("error")).toString());
        logWarning(self->m_proxyNote);
        self->updateProxyFeedback();
    });
}

void HosterPanel::updateProxyFeedback()
{
    const auto live = [this](qint64 id) {
        const HosterItem it = m_items.value(id);
        return it.viaProxy && it.state != kStateComplete;
    };
    // the selected one, else the one that moved last, else any
    qint64 id = 0;
    if (const QList<QTreeWidgetItem*> selected = m_tree->selectedItems(); selected.size() == 1)
        if (const qint64 s = selected.first()->data(ColName, kItemIdRole).toLongLong(); live(s))
            id = s;
    if (id == 0 && live(m_proxyItem))
        id = m_proxyItem;
    if (id == 0)
        for (auto it = m_items.cbegin(); it != m_items.cend() && id == 0; ++it)
            if (live(it.key()))
                id = it.key();
    QString text = m_proxyNote;
    if (text.isEmpty() && id != 0) {
        const HosterItem it = m_items.value(id);
        const auto state = it.state;
        QString status = state == kStatePaused ? tr("Paused, Resume starts the credit proxy download")
                                               : reasonText(it.reason,
                                                            it.reasonArg);
        if (status.isEmpty())
            status = stateText(state);
        if (const qint64 until = it.waitUntil; until > QDateTime::currentMSecsSinceEpoch())
            status += QStringLiteral(" (%1)").arg(QLocale().toString(QDateTime::fromMSecsSinceEpoch(until).time(), QLocale::ShortFormat));
        text = QStringLiteral("%1: %2").arg(it.name, status);
    }
    m_proxyLabel->setFullText(text);
}

void HosterPanel::onPuzzle(const IpcMessage& msg)
{
    const qint64 item = msg.field(0).toInteger();
    const quint64 puzzle = quint64(msg.field(1).toInteger());
    if (msg.field(5).toInteger() <= 0) {
        // answered elsewhere, or a solver was faster
        for (const QPointer<HosterPuzzleDialog>& d : std::as_const(m_puzzleDialogs))
            if (d && d->puzzle() == puzzle)
                QMetaObject::invokeMethod(d.data(), &HosterPuzzleDialog::closeSilently, Qt::QueuedConnection);
        return;
    }
    const QByteArray image = msg.field(2).toByteArray();
    QString name = m_items.value(item).name;
    auto* dlg = new HosterPuzzleDialog(image, msg.fieldString(3), name, msg.fieldString(4), int(msg.field(5).toInteger()),
                                       window(), QUrl(msg.fieldString(6)), msg.fieldString(7));
    dlg->setPuzzle(puzzle);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    ModalHost::adopt(dlg);   // usable while Options is open
    connect(dlg, &HosterPuzzleDialog::answered, this, [this, puzzle, dlg](const QString& text, bool skipHoster) {
        m_puzzleDialogs.removeAll(dlg);
        if (skipHoster) {
            // the core skips the hoster's other open puzzles; their dialogs go too
            for (const QPointer<HosterPuzzleDialog>& other : std::as_const(m_puzzleDialogs))
                if (other && other->host() == dlg->host())
                    QMetaObject::invokeMethod(other.data(), &QDialog::reject, Qt::QueuedConnection);
        }
        if (!m_ipc)
            return;
        IpcMessage req(IpcMsgType::AnswerHosterPuzzle);
        req.append(qint64(puzzle));
        req.append(text);
        req.append(skipHoster);
        m_ipc->sendRequest(std::move(req));
    });
    m_puzzleDialogs.removeAll(nullptr);
    m_puzzleDialogs << dlg;
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

void HosterPanel::onAccountChecked(const IpcMessage& msg)
{
    const QString host = msg.fieldString(0);
    const QString user = msg.fieldString(1);
    const QCborMap r = msg.field(2).toMap();
    const QString key = host + QLatin1Char('|') + user;
    if (r.value(QStringLiteral("error")).toString() == QLatin1StringView("puzzle"))
        return;   // the check goes on
    if (r.value(QStringLiteral("error")).toString() != QLatin1StringView("code")) {
        // the check ended (answered in another GUI, timed out): its window goes, nothing sent
        if (const QPointer<QDialog> dlg = m_codeAsks.take(key)) {
            dlg->setProperty("silent", true);
            dlg->reject();
        }
        noteExpired(host, user, r.value(QStringLiteral("expiredAt")).toInteger());
        return;
    }
    if (m_codeAsks.value(key))
        return;
    const QString title = r.value(QStringLiteral("codeTitle")).toString();
    QString text = r.value(QStringLiteral("codeText")).toString();
    if (r.value(QStringLiteral("codeAgain")).toBool())
        text = tr("The last code was not accepted (it may have expired). Use the newest one you got.")
               + (text.trimmed().isEmpty() ? QString() : QStringLiteral("\n\n") + text.trimmed());
    // never a dialog inside the IPC read
    QTimer::singleShot(0, this, [this, host, user, title, text] { askAccountCode(host, user, title, text); });
}

void HosterPanel::askAccountCode(const QString& host, const QString& user, const QString& title, const QString& text)
{
    const QString key = host + QLatin1Char('|') + user;
    if (!m_ipc || m_codeAsks.value(key))
        return;
    // like a puzzle: not modal, over Options too
    auto* dlg = new FitDialog(window());
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setWindowTitle(tr("Confirmation code for %1").arg(host));
    auto* layout = new QVBoxLayout(dlg);
    // the site's own words when it sent some ("We noticed a new sign in...")
    const QString why = text.trimmed().isEmpty()
                            ? tr("%1 asks for a confirmation code to log in as %2. Look in your e-mail or your "
                                 "authenticator app.")
                                  .arg(host, user.isEmpty() ? tr("this account") : user)
                            : text.trimmed();
    auto* label = new QLabel(why, dlg);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setToolTip(title);
    layout->addWidget(label);
    auto* edit = new QLineEdit(dlg);
    edit->setPlaceholderText(tr("Code"));
    layout->addWidget(edit);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dlg);
    buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
    layout->addWidget(buttons);
    connect(edit, &QLineEdit::textChanged, dlg, [buttons](const QString& t) {
        buttons->button(QDialogButtonBox::Ok)->setEnabled(!t.trimmed().isEmpty());
    });
    connect(buttons, &QDialogButtonBox::accepted, dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::reject);
    // OK: the code; Cancel or closed: an empty one, the login fails
    connect(dlg, &QDialog::finished, this, [this, dlg, edit, host, user, key](int result) {
        if (m_codeAsks.value(key) == dlg)
            m_codeAsks.remove(key);
        if (!m_ipc || dlg->property("silent").toBool())
            return;
        IpcMessage req(IpcMsgType::AnswerHosterAccountCode);
        req.append(host);
        req.append(user);
        req.append(result == QDialog::Accepted ? edit->text().trimmed() : QString());
        m_ipc->sendRequest(std::move(req));
    });
    m_codeAsks.insert(key, dlg);
    ModalHost::adopt(dlg);   // usable while Options is open
    dlg->resize(std::max(dlg->sizeHint().width(), 420), dlg->sizeHint().height());
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    edit->setFocus();
}

void HosterPanel::noteExpired(const QString& host, const QString& user, qint64 expiredAt)
{
    // JD asks at most once in 30 days per hoster; every status tells it again until it is renewed
    constexpr qint64 kAskEveryS = 30 * 24 * 3600;
    if (expiredAt <= 0 || !theUiState.hosterRenewAsk() || renewUrl(host).isEmpty())
        return;
    if (const qint64 asked = theUiState.hosterRenewAsked(host); asked > 0 && expiredAt - asked < kAskEveryS)
        return;
    theUiState.setHosterRenewAsked(host, expiredAt);
    // never a dialog inside the IPC read
    QTimer::singleShot(0, this, [this, host, user] { askRenew(host, user); });
}

void HosterPanel::askRenew(const QString& host, const QString& user)
{
    auto* box = new QMessageBox(QMessageBox::Question, tr("Renew your %1 premium account").arg(host),
                                user.isEmpty() ? tr("Your premium account at %1 has expired.").arg(host)
                                               : tr("Your premium account at %1 (user name: %2) has expired.").arg(host, user),
                                QMessageBox::Yes | QMessageBox::No, window());
    box->setObjectName(QStringLiteral("hosterRenewBox"));
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::PlainText);
    box->setInformativeText(tr("Downloads from there are limited until it is renewed. Open the website to renew it now?"));
    box->setDefaultButton(QMessageBox::Yes);
    box->setWindowModality(Qt::NonModal);
    connect(box, &QMessageBox::finished, this, [host](int answer) {
        if (answer == QMessageBox::Yes)
            QDesktopServices::openUrl(renewUrl(host));
    });
    ModalHost::show(box);   // usable while Options is open
}

void HosterPanel::onLinks(const IpcMessage& msg)
{
    const QCborArray links = msg.field(1).toArray();
    if (msg.field(0).toInteger() == 0 && msg.field(2).isMap()
        && msg.fieldMap(2).value(QStringLiteral("grabbed")).toBool()) {
        // the core put them into the Link Grabber: show it, no dialog
        const QCborMap c = msg.fieldMap(2);
        const bool cnl = c.value(QStringLiteral("cnl")).toBool();
        const bool ours = m_cnlTokens.remove(c.value(QStringLiteral("token")).toInteger());
        if (cnl && !ours)
            return;
        if (ours)
            emit clickNLoadArrived();
        showLinkGrabber();
        return;
    }
    if (msg.field(0).toInteger() == 0 && msg.field(2).isMap())
        onContainer(msg.fieldMap(2), links);
}

void HosterPanel::applyStatus(const QCborMap& st)
{
    const QCborMap h = st.value(QStringLiteral("hoster")).toMap();
    if (h.isEmpty())
        return;
    if (const bool on = h.value(QStringLiteral("enabled")).toBool(); on != m_enabled) {
        m_enabled = on;
        emit hostersEnabledChanged(on);
    }
    m_grabAll = h.value(QStringLiteral("grabAll")).toBool();
    m_grabber->setDeepCrawl(h.value(QStringLiteral("deepCrawl")).toBool());
    setGrabberOn(h.value(QStringLiteral("linkGrabber")).toBool());
    showFindOnEd3k(h.value(QStringLiteral("findOnEd3k")).toBool(true));
    m_proxyBuy = int(h.value(QStringLiteral("proxyBuy")).toInteger(m_proxyBuy));
    if (const bool watch = h.value(QStringLiteral("clipboard")).toBool(); watch != m_watchClipboard) {
        m_watchClipboard = watch;
        emit clipboardWatchChanged(watch);
    }
    // premium that ran out while no GUI was there
    for (const QCborValue& v : h.value(QStringLiteral("accounts")).toArray()) {
        const QCborMap a = v.toMap();
        noteExpired(a.value(QStringLiteral("host")).toString(), a.value(QStringLiteral("user")).toString(),
                    a.value(QStringLiteral("expiredAt")).toInteger());
    }
    // unfinished items still read from the temp dirs (a slow mount: minutes)
    const QCborMap loading = h.value(QStringLiteral("loading")).toMap();
    const bool on = !loading.isEmpty();
    const bool all = on && loading.value(QStringLiteral("all")).toBool();
    QSet<qint64> pkgs;
    for (const QCborValue& v : loading.value(QStringLiteral("packages")).toArray())
        pkgs.insert(v.toInteger());
    if (on != m_loadingItems || all != m_loadingAll || pkgs != m_loadingPackages) {
        if (on != m_loadingItems || all != m_loadingAll) {
            for (auto it = m_packages.cbegin(); it != m_packages.cend(); ++it)
                m_bulkPackages.insert(it.key());
        } else {
            m_bulkPackages.unite(pkgs - m_loadingPackages);
            m_bulkPackages.unite(m_loadingPackages - pkgs);
        }
        m_loadingItems = on;
        m_loadingAll = all;
        m_loadingPackages = std::move(pkgs);
        updateBulkPackages();
    }
    QString text;
    if (m_loadingItems) {
        const qint64 listed = loading.value(QStringLiteral("listed")).toInteger(-1);
        text = listed < 0 ? tr("Loading unfinished items: listing the temp folders...")
                          : tr("Loading unfinished items: %1 of %2 read...")
                                .arg(loading.value(QStringLiteral("read")).toInteger())
                                .arg(listed);
    } else if (!m_enabled)
        text = tr("Downloads from hosters are off (Options, ed3k, Hoster).");
    else if (const QCborMap r = h.value(QStringLiteral("resolver")).toMap(); !r.value(QStringLiteral("available")).toBool())
        text = tr("Resolver not ready: %1").arg(r.value(QStringLiteral("reason")).toString());
    else if (text = r.value(QStringLiteral("description")).toString(); text.isEmpty())
        // the sidecar not started yet: the installed engine's version
        if (const QString v = r.value(QStringLiteral("version")).toString(); !v.isEmpty())
            text = tr("JDownloader %1").arg(v);
    m_statusLabel->setText(text);
}

void HosterPanel::createSidebar()
{
    auto* bar = m_sidebar = new ActionSidebar(QStringLiteral("hoster"), this);
    bar->add("ListAdd.ico", tr("Add Links..."), this, [this] { promptAddLinks(); });
    bar->add("DLC.ico", tr("Open DLC..."), this, &HosterPanel::promptOpenContainer);
    bar->addSeparator();
    m_sidePause = bar->add("Pause.ico", tr("&Pause"), this, [this] { act(QStringLiteral("pause")); });
    m_sideResume = bar->add("Start.ico", tr("&Resume"), this, [this] { act(QStringLiteral("resume")); });
    m_sideRetry = bar->add("Restore.ico", tr("Retry"), this, [this] { act(QStringLiteral("retry")); });
    m_sideRemove = bar->add("ListRemove.ico", tr("Remove"), this, &HosterPanel::removeSelected);
    bar->addSeparator();
    m_sideFolder = bar->add("FolderOpen.ico", tr("Open folder"), this, [this] {
        if (const RowActions can = rowActions(selectedIds()); !can.folderDir.isEmpty())
            openFolderOf(can.folderNeeds, can.folderDir, {});
    });
    m_sidePreview = bar->add("Preview.ico", tr("Pre&view"), this, [this] {
        if (const qint64 id = rowActions(selectedIds()).previewId; id != 0)
            previewItem(id);
    });
    m_sideCopy = bar->add("Copy.ico", tr("Copy link"), this, &HosterPanel::copyLinks);
    bar->addSeparator();
    m_sideCategory = bar->add("Category.ico", CategoryTabBar::assignMenuText(), this, [this] {
        if (const QList<qint64> ids = selectedIds(); !ids.isEmpty())
            m_categoryTabBar->popupAssignMenu([this, ids](int category) {
                sendValue({}, {}, ids, QStringLiteral("category"), category);
            });
    });
}

HosterPanel::RowActions HosterPanel::rowActions(const QList<qint64>& ids) const
{
    RowActions can;
    const QList<QTreeWidgetItem*> selection = m_tree->selectedItems();
    can.served = std::ranges::any_of(selection, [](const QTreeWidgetItem* r) { return r->data(ColName, kServedRole).toBool(); });
    // a video or audio file, not packed: the player streams it as it downloads; a package
    // plays its main video
    if (selection.size() == 1 && selection.first()->data(ColName, kItemIdRole).toLongLong() == 0) {
        can.previewId = mainVideoOf(ids);
    } else if (ids.size() == 1) {
        const HosterItem it = m_items.value(ids.first());
        if (previewable(it) && isPlayableMedia(it.name))
            can.previewId = ids.first();
    }
    for (const qint64 id : ids) {
        const HosterItem it = m_items.value(id);
        const auto state = it.state;
        const auto reason = it.reason;
        // only what one of the selected can do: pause a running one, resume a paused or failed one
        can.pause = can.pause || state < kStatePaused;
        can.resume = can.resume || state == kStatePaused || state > kStateComplete || !missingFolder(it).isEmpty();
        // Waiting, Gone, Needs you, No resolver, Failed; a failed extraction; a folder (its links replace it)
        can.retry = can.retry || state == 4 || state >= 9
            || (state == kStateComplete
                && (reason == kReasonUnpackFailed || reason == kReasonUnpackPassword || reason == kReasonFolder));
        // the folder of the first complete one; a package's is its own folder
        if (can.folderDir.isEmpty() && state == kStateComplete && !it.fileBase.isEmpty()) {
            can.folderDir = folderOf(it);
            can.folderNeeds = openTargetOf(it);
        }
    }
    return can;
}

void HosterPanel::updateActions()
{
    const QList<qint64> ids = selectedIds();
    const RowActions can = rowActions(ids);
    // a row fetched for an ed3k node: read only
    const bool any = !ids.isEmpty() && !can.served;
    m_sidePause->setEnabled(any && can.pause);
    m_sideResume->setEnabled(any && can.resume);
    m_sideRetry->setEnabled(any && can.retry);
    m_sideRemove->setEnabled(any);
    m_sideFolder->setEnabled(any && !can.folderDir.isEmpty());
    m_sidePreview->setEnabled(any && can.previewId != 0 && !m_streamToken.isEmpty());
    m_sideCopy->setEnabled(any);
    m_sideCategory->setEnabled(any);
}

void HosterPanel::removeSelected()
{
    const int n = int(selectedIds().size());
    if (n > 0
        && QMessageBox::question(this, tr("Remove"), tr("Remove %n download(s) from the list?", nullptr, n),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               == QMessageBox::Yes)
        act(QStringLiteral("remove"));
}

QList<qint64> HosterPanel::selectedIds() const
{
    // a package row stands for its items; an item selected with its package counts once
    QList<qint64> out;
    QSet<qint64> seen;   // a package of thousands: no list scan per item
    // fetched for an ed3k node: no action takes it
    const auto take = [&out, &seen](const QTreeWidgetItem* row) {
        if (const qint64 id = row->data(ColName, kItemIdRole).toLongLong();
            id != 0 && !row->data(ColName, kServedRole).toBool() && !seen.contains(id)) {
            seen.insert(id);
            out << id;
        }
    };
    for (QTreeWidgetItem* row : m_tree->selectedItems()) {
        take(row);
        // a package acts on its items the filter shows
        for (int i = 0; i < row->childCount(); ++i)
            if (!row->child(i)->isHidden())
                take(row->child(i));
    }
    return out;
}

QStringList HosterPanel::clipboardLinks()
{
    return Clipboard::httpLinksIn(Clipboard::text());
}

void HosterPanel::openRow(QTreeWidgetItem* row)
{
    if (!row)
        return;
    const HosterItem it = m_items.value(row->data(ColName, kItemIdRole).toLongLong());
    if (it.state == kStateComplete && !it.served)
        openFolderOf(openTargetOf(it), folderOf(it), it.name);
}

void HosterPanel::openFolderOf(const QString& needs, const QString& folder, const QString& name)
{
    const auto open = [this, folder] { openLocal(this, folder); };
    if (localCore())
        whenLocalFile(this, needs, name, open);
    else
        open();
}

bool HosterPanel::localCore() const
{
    return m_ipc && m_ipc->isLocalConnection();
}

void HosterPanel::moveToFolder()
{
    QStringList ids;
    QHash<QString, QString> names;
    for (const qint64 id : selectedIds()) {
        const HosterItem it = m_items.value(id);
        ids << QString::number(id);
        names.insert(ids.last(), it.name);
    }
    // the list follows by its pushes
    MoveDownloadsAction::run(this, m_ipc, {{MoveDownloadsAction::Network::Hoster, ids}}, names, {}, {});
}

void HosterPanel::copyLinks()
{
    QStringList urls;
    for (const qint64 id : selectedIds())
        urls << m_items.value(id).url;
    if (!urls.isEmpty())
        Clipboard::setText(urls.join(QLatin1Char('\n')));
}

void HosterPanel::pasteLinks(const QStringList& links)
{
    if (m_grabAll) {
        showLinkGrabber();
        m_grabber->grab(links.join(QLatin1Char('\n')), tr("Clipboard"));
        return;
    }
    addLinks(links);
}

void HosterPanel::showFindOnEd3k(bool on)
{
    m_findOnEd3k = on;
    m_findCheck->setChecked(on);
    m_grabber->setFindOnEd3k(on);
}

void HosterPanel::sendFindOnEd3k(bool on)
{
    const bool before = m_findOnEd3k;
    showFindOnEd3k(on);   // the other tab's box too
    if (!m_ipc || !m_ipc->isConnected()) {
        showFindOnEd3k(before);
        return;
    }
    IpcMessage req(IpcMsgType::SetPreferences);
    req.append(QStringLiteral("ed3kHosterFindOnEd3k"));
    req.append(on);
    const QPointer<HosterPanel> self(this);
    m_ipc->sendRequest(std::move(req), [self, before](const IpcMessage& r) {
        if (self && !r.fieldBool(0))
            self->showFindOnEd3k(before);
    });
}

void HosterPanel::setGrabberOn(bool on)
{
    if (on == m_grabberOn)
        return;
    m_grabberOn = on;
    if (on) {
        m_tabs->insertTab(1, m_grabber, menuIcon("ListAdd.ico"), tr("Link Grabber (%1)").arg(m_grabber->packageCount()));
    } else if (const int i = m_tabs->indexOf(m_grabber); i >= 0) {
        m_tabs->removeTab(i);
        m_grabber->hide();
    }
    m_tabs->tabBar()->setVisible(m_tabs->count() > 1);
}

void HosterPanel::dragEnterEvent(QDragEnterEvent* event)
{
    if (!gui::containerDropFiles(event->mimeData()).isEmpty())
        event->acceptProposedAction();
}

void HosterPanel::dragMoveEvent(QDragMoveEvent* event)
{
    if (!gui::containerDropFiles(event->mimeData()).isEmpty())
        event->acceptProposedAction();
}

void HosterPanel::dropEvent(QDropEvent* event)
{
    // onto the Link Grabber: added there at once, renamed and given passwords there
    const bool toGrabber = m_grabberOn && m_grabber->isVisible()
                           && m_grabber->rect().contains(m_grabber->mapFrom(this, event->position().toPoint()));
    if (acceptContainerDrop(event->mimeData(), toGrabber))
        event->acceptProposedAction();
}

void HosterPanel::onContainer(const QCborMap& c, const QCborArray& links)
{
    // a copied link (GrabLinks ask): only the GUI that sent it asks, none found: nothing
    if (c.value(QStringLiteral("grab")).toBool()) {
        if (!m_grabTokens.remove(c.value(QStringLiteral("token")).toInteger()) || links.isEmpty())
            return;
    }
    const bool grab = c.value(QStringLiteral("grab")).toBool();
    // Click'n'Load: only the GUI the page posted to asks (pushes reach every GUI)
    const bool cnl = c.value(QStringLiteral("cnl")).toBool() || grab;
    const bool ours = m_cnlTokens.remove(c.value(QStringLiteral("token")).toInteger());
    if (cnl && !ours && !grab)
        return;
    if (ours)
        emit clickNLoadArrived();
    QString fileName = c.value(QStringLiteral("fileName")).toString();
    if (grab) {
        fileName = tr("the clipboard");
    } else if (cnl) {
        const QString source = c.value(QStringLiteral("source")).toString();
        const QString host = QUrl(source).host();
        fileName = !host.isEmpty() ? host : !source.isEmpty() ? source.left(80) : tr("Click'n'Load");
    }
    const QString title = cnl ? tr("Click'n'Load") : tr("Open DLC");
    if (cnl && links.isEmpty()) {
        const QString code = c.value(QStringLiteral("code")).toString();
        QString why = code == QLatin1StringView("unavailable")
                          ? tr("The hoster resolver is not ready.")
                          : tr("The page sent no links that can be downloaded, or they could not be decrypted.");
        if (const QString text = c.value(QStringLiteral("text")).toString(); !text.isEmpty())
            why += QStringLiteral("\n\n") + text;
        QMessageBox::warning(window(), title, tr("%1: %2").arg(fileName, why));
        return;
    }
    if (links.isEmpty()) {
        const QString code = c.value(QStringLiteral("code")).toString();
        const QString text = c.value(QStringLiteral("text")).toString();
        QString why;
        if (code == QLatin1StringView("limit"))
            why = tr("The DLC key service refuses for now: too many containers were opened. Try again in a few minutes.");
        else if (code == QLatin1StringView("invalid"))
            why = tr("This is no valid link container, or it holds no links.");
        else if (code == QLatin1StringView("password"))
            why = tr("The container is protected by a password.");
        else if (code == QLatin1StringView("noPlugin"))
            why = tr("No plugin reads this kind of file.");
        else if (code == QLatin1StringView("bad"))
            why = tr("The installed hoster resolver cannot read link containers yet; a newer eMule Qt brings one.");
        else if (code == QLatin1StringView("unavailable"))
            why = tr("The hoster resolver is not ready.");
        else
            why = tr("The container could not be read.");
        if (!text.isEmpty() && code != QLatin1StringView("bad"))
            why += QStringLiteral("\n\n") + text;
        QMessageBox::warning(window(), title, tr("%1: %2").arg(fileName, why));
        return;
    }

    // a container may hold several packages: one per name, in the container's order
    QStringList packages;
    for (const QCborValue& v : links)
        if (const QString p = v.toMap().value(QStringLiteral("package")).toString(); !packages.contains(p))
            packages << p;
    const bool single = packages.size() == 1;

    if (cnl)
        logInfo(QStringLiteral("%1: %2 link(s) from %3, asking which to add")
                    .arg(argStr(grab ? QStringLiteral("Clipboard") : QStringLiteral("Click'n'Load")),
                         argStr(links.size()),
                         argStr(fileName)));
    QList<HosterContainerLinksDialog::Link> rows;
    QStringList passwords;
    for (const QCborValue& v : links) {
        const QCborMap l = v.toMap();
        rows.append({.url = l.value(QStringLiteral("url")).toString(),
                     .name = l.value(QStringLiteral("name")).toString(),
                     .package = l.value(QStringLiteral("package")).toString(),
                     .size = l.value(QStringLiteral("size")).toInteger()});
        for (const QCborValue& pw : l.value(QStringLiteral("passwords")).toArray())
            if (const QString t = pw.toString(); !t.isEmpty() && !passwords.contains(t))
                passwords << t;
    }
    // suggested package: a container file's name; Click'n'Load and copied links: their own package
    QString package;
    if (!cnl)
        package = QFileInfo(fileName).completeBaseName();
    else if (single)
        package = !packages.first().isEmpty() ? packages.first() : grab ? QString() : fileName;
    const QString label = grab  ? tr("You copied %n hoster link(s). Add which?", nullptr, int(links.size()))
                          : cnl ? tr("%1 sent %n link(s) (Click'n'Load). Add which?", nullptr, int(links.size())).arg(fileName)
                                : tr("The container holds %n link(s). Add which?", nullptr, int(links.size()));
    HosterContainerLinksDialog dlg(grab ? tr("Copied hoster links") : tr("Links of %1").arg(fileName), label, rows,
                                   package, passwords, !single, m_ipc, window());
    if (dlg.exec() != QDialog::Accepted)
        return;
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, title, tr("Not connected to the eMule core."));
        return;
    }

    // a package name given: all checked links in it; none: the container's own packages
    const QList<int> checked = dlg.checkedLinks();
    const QString name = dlg.packageName();
    const QStringList groups = name.isEmpty() ? packages : QStringList{name};
    for (const QString& pkg : groups) {
        QList<QStringList> files;
        for (const int i : checked)
            if (!name.isEmpty() || rows.at(i).package == pkg)
                files.append(QStringList{rows.at(i).url});
        if (!files.isEmpty())
            addLinks(files, pkg, 0, dlg.passwords(), dlg.addPaused(), dlg.downloadDir(), true);
    }
}

void HosterPanel::setFilter(int filter)
{
    m_filter = std::clamp(filter, 0, int(FilterCount) - 1);
    theUiState.setHosterFilter(m_filterBar->current());
    applyAllFilters();
}

void HosterPanel::setTextFilter(const QStringList& tokens, int column)
{
    m_textTokens = tokens;
    m_textColumn = column;
    applyAllFilters();
}

void HosterPanel::applyAllFilters()
{
    for (QTreeWidgetItem* row : std::as_const(m_rows))
        applyFilter(row);
    for (QTreeWidgetItem* row : std::as_const(m_packages))
        syncPackageVisibility(row);
}

void HosterPanel::applyFilter(QTreeWidgetItem* row)
{
    // A package name matches all its items, "Proxy downloads" those of its packages
    const auto textMatches = [&] {
        if (FilterEdit::matches(m_textTokens, row->text(m_textColumn)))
            return true;
        for (const QTreeWidgetItem* p = row->parent(); p && m_textColumn == ColName; p = p->parent())
            if (FilterEdit::matches(m_textTokens, p->text(ColName)))
                return true;
        return false;
    };
    const HosterItem& item = itemOf(row->data(ColName, kItemIdRole).toLongLong());
    const bool hide = !matchesFilter(item, m_filter) || !inCategory(item, m_categoryTabBar->currentCategory())
                      || (!m_textTokens.isEmpty() && !textMatches());
    // only on a change: after a row was added, setHidden/setSelected sort all rows
    if (hide == row->isHidden())
        return;
    if (hide)
        row->setSelected(false);
    row->setHidden(hide);
}

void HosterPanel::syncPackageVisibility(QTreeWidgetItem* row)
{
    bool shown = false;
    for (int i = 0; i < row->childCount() && !shown; ++i)
        shown = !row->child(i)->isHidden();
    if (shown != row->isHidden())
        return;
    if (!shown)
        row->setSelected(false);
    row->setHidden(!shown);
}

void HosterPanel::updateFilterCounts()
{
    std::array<int, FilterCount> counts{};
    const int category = m_categoryTabBar->currentCategory();
    for (const HosterItem& it : std::as_const(m_items)) {
        if (!inCategory(it, category))
            continue;
        for (int f = 0; f < FilterCount; ++f)
            if (matchesFilter(it, f))
                ++counts[std::size_t(f)];
    }
    m_filterBar->setCounts(counts);
    // tab label: root rows = packages + loose links, as Link Grabber / Uploads
    if (m_tree)
        m_tabs->setTabText(0, tr("Downloads (%1)").arg(m_tree->topLevelItemCount()));
}

bool HosterPanel::inCategory(const HosterItem& item, int category) const
{
    CategoryRowFacts facts;
    facts.category = item.category;
    facts.fileName = item.name;
    const auto state = shownState(item);
    facts.unfinished = state != kStateComplete;
    facts.state = state == kStatePaused       ? CategoryRowFacts::Paused
                  : state > kStateComplete    ? CategoryRowFacts::Erroneous
                  : item.speed > 0 ? CategoryRowFacts::Transferring
                  : state < kStateComplete    ? CategoryRowFacts::Waiting
                                              : CategoryRowFacts::Other;
    return categoryShowsRow(m_categoryTabBar->categories(), category, facts);
}

int HosterPanel::rowsInCategory(int category) const
{
    return int(std::ranges::count_if(m_items, [&](const HosterItem& it) { return inCategory(it, category); }));
}

void HosterPanel::populateCategoryMenu(QMenu* menu, int category)
{
    m_categoryTabBar->addViewFilterMenu(menu, category);
    menu->addSeparator();
    const auto addOp = [&](const char* icon, const QString& text, const QString& op) {
        menu->addAction(menuIcon(icon), text, this, [this, category, op] {
            QList<qint64> ids;
            for (auto it = m_items.cbegin(); it != m_items.cend(); ++it)
                if (!it->served && inCategory(*it, category))
                    ids << it.key();
            sendOp(ids, op);
        });
    };
    addOp("Pause.ico", tr("&Pause"), QStringLiteral("pause"));
    addOp("Start.ico", tr("&Resume"), QStringLiteral("resume"));
}

void HosterPanel::setCategoryCell(QTreeWidgetItem* row, int category)
{
    row->setText(ColCategory, category > 0 ? m_categoryTabBar->categoryTitle(category) : QString());
}

void HosterPanel::setHosterIcon(QTreeWidgetItem* row, const QString& host, bool force)
{
    if (!force && row->data(ColHoster, kHostRole).toString() == host)
        return;   // composed once, not per refresh
    row->setData(ColHoster, kHostRole, host);
    HosterIcons* icons = HosterIcons::of(m_ipc);
    row->setIcon(ColHoster, icons && !host.isEmpty() ? icons->iconWithFlag(host) : QIcon());
}

void HosterPanel::refreshHosterIcons(const QString& host)
{
    const auto update = [&](QTreeWidgetItem* row) {
        const QString h = row->data(ColHoster, kHostRole).toString();
        if (!h.isEmpty() && (host.isEmpty() || h.compare(host, Qt::CaseInsensitive) == 0))
            setHosterIcon(row, h, true);
    };
    for (QTreeWidgetItem* row : std::as_const(m_rows))
        update(row);
    for (QTreeWidgetItem* row : std::as_const(m_packages))
        update(row);
    m_hostsDelegate->clearIcons();   // package rows with several hosts
    m_tree->viewport()->update();
}

bool HosterPanel::proxyRowsShown() const
{
    return m_showCache && m_showCache->isChecked() && thePrefs.showExtControls();
}

void HosterPanel::pollProxyCache()
{
    if (!proxyRowsShown() || !m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetProxyCache), [self = QPointer(this)](const IpcMessage& r) {
        if (self && r.fieldBool(0))
            self->applyProxyCache(r.fieldMap(1).value(QStringLiteral("rows")).toArray());
    });
}

void HosterPanel::applyProxyCache(const QCborArray& rows)
{
    m_cacheRows = rows;
    QSet<qint64> keep;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool bulk = m_bulkFill;
    m_bulkFill = true;   // counts once below
    // links fetched for nodes: pushed by themselves, only the switch adds or drops them here
    const QMap<qint64, HosterItem> served = m_servedItems;   // upsert() writes to it
    for (auto it = served.cbegin(); it != served.cend(); ++it) {
        if (!proxyRowsShown() && m_rows.contains(it.key()))
            dropRow(it.key());
        else if (proxyRowsShown() && !m_rows.contains(it.key()))
            upsert(it.value());
    }
    for (const QCborValue& v : proxyRowsShown() ? rows : QCborArray{}) {
        const QCborMap m = v.toMap();
        // a node's row shows it already
        if (m.value(QStringLiteral("served")).toBool())
            continue;
        const QString link = m.value(QStringLiteral("link")).toString();
        const qint64 size = m.value(QStringLiteral("size")).toInteger();
        const QString key = link + u'-' + QString::number(size);
        qint64& id = m_cacheIds[key];
        if (id == 0)
            id = kCacheBase + ++m_nextCacheId;
        keep.insert(id);
        const bool whole = m.value(QStringLiteral("whole")).toBool();
        const bool fetching = m.value(QStringLiteral("fetching")).toBool();
        const qint64 held = m.value(QStringLiteral("held")).toInteger();
        qint64 speed = 0;
        if (const auto prev = m_cacheAt.constFind(id); fetching && prev != m_cacheAt.cend() && now > prev->second
                                                       && held >= prev->first)
            speed = (held - prev->first) * 1000 / (now - prev->second);
        m_cacheAt.insert(id, {held, now});
        const QString error = whole || fetching ? QString() : m.value(QStringLiteral("error")).toString();
        QString name = m.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            name = link.left(16);
        HosterItem row;
        row.id = id;
        row.name = name;
        row.host = m_texts.share(m.value(QStringLiteral("host")).toString());
        row.size = size;
        row.done = held;
        row.speed = speed;
        row.state = whole ? kStateComplete : fetching ? kStateDownloading : !error.isEmpty() ? kStateFailed : kStatePaused;
        row.served = true;
        row.proxyCache = true;
        row.servedState = whole ? 3 : fetching ? 1 : held > 0 ? 5 : 6;
        row.servedError = error;
        row.packageId = kProxyRoot;
        upsert(row);
    }
    for (auto it = m_cacheIds.begin(); it != m_cacheIds.end();) {
        if (keep.contains(it.value())) {
            ++it;
            continue;
        }
        const qint64 id = it.value();
        m_cacheAt.remove(id);
        it = m_cacheIds.erase(it);
        dropRow(id);
    }
    m_bulkFill = bulk;
    if (!bulk)
        updateSummaries();
}

void HosterPanel::updateSummaries()
{
    m_summaryTimer->stop();
    QElapsedTimer took;
    took.start();
    updateBulkPackages();
    renumber();
    updateFilterCounts();
    updateProxyFeedback();
    updateActions();
    // pushes that come one per loop turn: a long list is not summed for each
    m_summaryTimer->setInterval(SortHold::paceMs(took.elapsed()));
}

bool HosterPanel::sortedByLiveColumn() const
{
    const int col = m_tree->sortColumn();
    return col == ColProgress || col == ColSpeed || col == ColStatus || col == ColRemaining;
}

void HosterPanel::renumber()
{
    if (!std::exchange(m_renumber, false))
        return;
    if (m_tree->sortColumn() == ColNumber)
        m_sortHold.hold();
    // proxy rows are no download of the user's
    numberInAddedOrder(m_rows, m_packages, ColNumber,
                       [](const QTreeWidgetItem* r) { return r->data(ColName, kServedRole).toBool(); });
}

void HosterPanel::updateBulkPackages()
{
    if (m_bulkPackages.size() > 1 && sortedByLiveColumn())
        m_sortHold.hold();
    // by id: "Proxy downloads" after the node packages in it
    QList<qint64> ids = std::exchange(m_bulkPackages, {}).values();
    std::ranges::sort(ids);
    for (const qint64 id : std::as_const(ids))
        updatePackage(id);
}

IpcMessage HosterPanel::addLinksRequest(const QList<QStringList>& files, const QString& package, qint64 packageId,
                                        const QStringList& passwords, bool paused, const QString& destDir,
                                        bool remember)
{
    QCborArray list;
    QStringList firsts;
    for (const QStringList& urls : files) {
        if (urls.isEmpty())
            continue;
        list.append(QCborArray::fromStringList(urls));
        firsts << urls.first();
    }
    IpcMessage req(IpcMsgType::AddHosterLinks);
    req.append(firsts.join(QLatin1Char('\n')));
    req.append(list);
    req.append(package.trimmed());
    req.append(packageId);
    req.append(QCborArray::fromStringList(passwords));
    req.append(QCborMap{});   // archive entries: all
    req.append(paused);
    req.append(destDir);   // empty: the remembered one
    req.append(remember);
    return req;
}

} // namespace eMule
