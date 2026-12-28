/// @file HosterUploadsPanel.cpp
/// @brief The Uploads tab of the Hoster tab — implementation.

#include "pch.h"

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "panels/HosterUploadsPanel.h"

#include "app/IpcClient.h"
#include "IpcMessage.h"
#include "controls/ActionSidebar.h"
#include "controls/TorrentListModel.h"
#include "controls/TorrentProgressDelegate.h"
#include "utils/AsyncMessageBox.h"
#include "utils/Clipboard.h"
#include "utils/FileTypeIcons.h"
#include "utils/HosterHostsDelegate.h"
#include "utils/HosterIcons.h"
#include "utils/ListActivation.h"
#include "utils/MenuUtils.h"
#include "utils/PanelPoller.h"
#include "utils/StringUtils.h"

#include <QDir>
#include <QCborArray>
#include <QDateTime>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

enum Column { ColName, ColSize, ColProgress, ColStatus, ColSpeed, ColHosters, ColFormat, ColAdded, ColNote, ColCount };

/// ColName data: the job id (job and volume rows), the volume index (-1: a job row)
constexpr int kJobIdRole = Qt::UserRole + 1;
constexpr int kVolumeRole = Qt::UserRole + 2;
/// ColHosters: the hosts HosterHostsDelegate draws (favicon, flag) and their labels
constexpr int kHostsRole = Qt::UserRole + 3;
constexpr int kHostLabelsRole = Qt::UserRole + 4;

/// Sorts numbers by the value kept in UserRole, text otherwise.
class UploadRow : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;
    bool operator<(const QTreeWidgetItem& other) const override
    {
        const int col = treeWidget() ? treeWidget()->sortColumn() : 0;
        const QVariant a = data(col, Qt::UserRole);
        const QVariant b = other.data(col, Qt::UserRole);
        if (a.isValid() && b.isValid())
            return a.toDouble() < b.toDouble();
        return text(col).localeAwareCompare(other.text(col)) < 0;
    }
};

QString str(const QCborMap& m, const char* key)
{
    return m.value(QLatin1StringView(key)).toString();
}

double num(const QCborMap& m, const char* key)
{
    return m.value(QLatin1StringView(key)).toDouble();
}

bool isActive(const QString& state)
{
    return state == u"queued" || state == u"packing" || state == u"uploading";
}

QString stateText(const QString& state)
{
    if (state == u"queued")
        return HosterUploadsPanel::tr("Queued");
    if (state == u"packing")
        return HosterUploadsPanel::tr("Packing");
    if (state == u"uploading")
        return HosterUploadsPanel::tr("Uploading");
    if (state == u"done")
        return HosterUploadsPanel::tr("Complete");
    if (state == u"paused")
        return HosterUploadsPanel::tr("Paused");
    if (state == u"failed")
        return HosterUploadsPanel::tr("Failed");
    return state;
}

/// Bytes the job has to send: every volume once per copy (before packing: the file's size).
double targetBytes(const QCborMap& job)
{
    const double copies = std::max(1.0, num(job, "copies"));
    double sum = 0;
    for (const QCborValue& v : job.value(QStringLiteral("volumes")).toArray())
        sum += num(v.toMap(), "size");
    return (sum > 0 ? sum : num(job, "size")) * copies;
}

QStringList linksOf(const QCborMap& job)
{
    QStringList out;
    for (const QCborValue& v : job.value(QStringLiteral("volumes")).toArray())
        for (const QCborValue& l : v.toMap().value(QStringLiteral("links")).toArray())
            if (!l.toMap().value(QStringLiteral("offline")).toBool())
                out << str(l.toMap(), "url");
    return out;
}

/// The TorrentProgressDelegate roles: @p buckets 0..255 each (a volume's share of its copies),
/// @p pct the strip on top, @p ok false draws missing parts red (a failed job).
void setBar(QTreeWidgetItem* row, const QByteArray& buckets, double pct, bool complete, bool paused, bool ok)
{
    row->setData(ColProgress, kTorrentBarRole, buckets);
    row->setData(ColProgress, kTorrentBarPercentRole, pct);
    row->setData(ColProgress, kTorrentBarCompleteRole, complete);
    row->setData(ColProgress, kTorrentBarPausedRole, paused);
    row->setData(ColProgress, kTorrentBarSourcesRole, ok ? 1 : 0);
}

/// A volume's live copies of @p copies as a 0..255 share.
char share(const QCborMap& volume, int copies)
{
    int live = 0;
    for (const QCborValue& l : volume.value(QStringLiteral("links")).toArray())
        live += l.toMap().value(QStringLiteral("offline")).toBool() ? 0 : 1;
    return char(std::clamp(live * 255 / std::max(1, copies), 0, 255));
}

QString when(double ms)
{
    return ms > 0 ? QLocale().toString(QDateTime::fromMSecsSinceEpoch(qint64(ms)), QLocale::ShortFormat) : QString();
}

} // namespace

HosterUploadsPanel::HosterUploadsPanel(QWidget* parent)
    : QWidget(parent)
{
    auto* outer = new QHBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    createSidebar();
    outer->addWidget(m_sidebar);
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(4, 4, 4, 4);
    outer->addLayout(layout, 1);

    auto* bar = new QHBoxLayout;
    auto* title = new QLabel(tr("Hoster uploads"), this);
    QFont f = title->font();
    f.setBold(true);
    title->setFont(f);
    bar->addWidget(title);
    m_statusLabel = new QLabel(this);
    bar->addWidget(m_statusLabel, 1);
    layout->addLayout(bar);

    m_tree = new ListTreeWidget(this);
    m_tree->setColumnCount(ColCount);
    m_tree->setHeaderLabels({tr("File Name"), tr("Size"), tr("Progress"), tr("Status"), tr("Speed"), tr("Hosters"),
                             tr("Format"), tr("Added"), tr("Note")});
    m_tree->setRootIsDecorated(true);
    m_tree->setUniformRowHeights(true);
    m_tree->setSortingEnabled(true);
    m_tree->sortByColumn(ColAdded, Qt::DescendingOrder);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(m_tree, 1);
    m_tree->bindColumns(QStringLiteral("hosterUploadList"), {280, 80, 70, 200, 80, 180, 60, 120});
    // a part per volume: grey with all its copies up, blue while missing, red once the job failed
    m_tree->setItemDelegateForColumn(ColProgress, new TorrentProgressDelegate(m_tree));
    // favicon + server flag before each hoster, as on the Downloads tab
    m_hostsDelegate = new HosterHostsDelegate(m_tree, [this](const QString& host) {
        HosterIcons* icons = HosterIcons::of(m_ipc);
        return icons ? icons->iconWithFlag(host) : QIcon();
    }, kHostsRole, kHostLabelsRole, 1);
    m_tree->setItemDelegateForColumn(ColHosters, m_hostsDelegate);
    m_tree->header()->setSectionResizeMode(QHeaderView::Interactive);
    m_tree->header()->setStretchLastSection(true);
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &HosterUploadsPanel::showContextMenu);

    ListKeyHandlers keys;
    keys.remove = [this] { act(QStringLiteral("remove")); };
    keys.copy = [this] { copyLinks(); };
    keys.refresh = [this] { refresh(); };
    keys.find = true;
    keys.expandKeys = true;
    keys.escapeDeselects = true;
    bindListKeys(m_tree, std::move(keys));
    m_sidebar->addFind(m_tree);
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this, &HosterUploadsPanel::updateActions);
    updateActions();

    // progress comes without a push: polled while the tab shows
    m_poller = new PanelPoller(this, [this] { refresh(); });
    m_poller->setInterval(2000);
    m_poller->setEnabled(false);
}

HosterUploadsPanel::~HosterUploadsPanel() = default;

void HosterUploadsPanel::setIpcClient(IpcClient* ipc)
{
    m_ipc = ipc;
    if (!m_ipc)
        return;
    m_hostsDelegate->follow(m_ipc);
    connect(m_ipc, &IpcClient::connected, this, [this] {
        m_poller->setEnabled(true);
        refresh();
    });
    connect(m_ipc, &IpcClient::disconnected, this, [this] { m_poller->setEnabled(false); });
    connect(m_ipc, &IpcClient::hosterUploadsChanged, this, [this](const IpcMessage& msg) { apply(msg.fieldMap(0)); });
    m_poller->setEnabled(m_ipc->isConnected());
    if (m_ipc->isConnected())
        refresh();
}

// -- private --------------------------------------------------------------

void HosterUploadsPanel::refresh()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;
    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetHosterUploads), [self = QPointer<HosterUploadsPanel>(this)](const IpcMessage& resp) {
        if (!self)
            return;
        if (resp.type() == IpcMsgType::Result && resp.fieldBool(0))
            self->apply(resp.fieldMap(1));
        else
            self->m_statusLabel->setText(resp.fieldMap(1).value(QStringLiteral("error")).toString());
    });
}

void HosterUploadsPanel::apply(const QCborMap& data)
{
    m_keep.clear();
    for (const QCborValue& v : data.value(QStringLiteral("keep")).toArray())
        m_keep.insert(v.toString());
    // speed: bytes since the last data, at most once a second
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 dt = now - m_lastAt;
    const bool measure = m_lastAt > 0 && dt >= 1000;
    if (m_lastAt == 0 || measure)
        m_lastAt = now;

    QSet<QString> seen;
    int running = 0;
    const bool sorting = m_tree->isSortingEnabled();
    m_tree->setSortingEnabled(false);
    for (const QCborValue& v : data.value(QStringLiteral("jobs")).toArray()) {
        QCborMap job = v.toMap();
        const QString id = str(job, "id");
        if (id.isEmpty())
            continue;
        seen.insert(id);
        const double uploaded = num(job, "uploaded");
        if (measure) {
            const double before = m_lastUploaded.value(id, uploaded);
            job.insert(QStringLiteral("speed"), std::max(0.0, (uploaded - before) * 1000.0 / double(dt)));
            m_lastUploaded[id] = uploaded;
        } else {
            if (!m_lastUploaded.contains(id))
                m_lastUploaded[id] = uploaded;
            job.insert(QStringLiteral("speed"), m_jobs.value(id).value(QStringLiteral("speed")));
        }
        if (!job.value(QStringLiteral("running")).toArray().isEmpty())
            ++running;
        QTreeWidgetItem* row = m_rows.value(id);
        if (!row) {
            row = new UploadRow(m_tree);
            row->setData(ColName, kJobIdRole, id);
            row->setData(ColName, kVolumeRole, -1);
            m_rows.insert(id, row);
        }
        m_jobs.insert(id, job);
        fillJob(row, job);
        fillVolumes(row, job);
    }
    for (auto it = m_rows.begin(); it != m_rows.end();) {
        if (seen.contains(it.key())) {
            ++it;
            continue;
        }
        m_jobs.remove(it.key());
        m_lastUploaded.remove(it.key());
        delete it.value();
        it = m_rows.erase(it);
    }
    m_tree->setSortingEnabled(sorting);

    QStringList parts;
    if (!data.value(QStringLiteral("enabled")).toBool())
        parts << tr("off in the options");
    else if (data.value(QStringLiteral("auto")).toBool())
        parts << tr("automatic uploads on");
    parts << tr("%n job(s)", nullptr, int(m_jobs.size()));
    if (running > 0)
        parts << tr("%n uploading", nullptr, running);
    if (const double day = num(data, "dayBytes"); day > 0)
        parts << tr("%1 today").arg(formatByteSize(day));
    m_statusLabel->setText(QStringLiteral("  ") + parts.join(QStringLiteral(" · ")));
    updateActions();
    emit countChanged(int(m_jobs.size()), running);
}

void HosterUploadsPanel::fillJob(QTreeWidgetItem* row, const QCborMap& job)
{
    const QString state = str(job, "state");
    const QString name = str(job, "name");
    row->setText(ColName, name);
    row->setIcon(ColName, fileTypeIconForName(name));
    const double size = num(job, "size");
    row->setText(ColSize, formatByteSize(size));
    row->setData(ColSize, Qt::UserRole, size);

    const double target = targetBytes(job);
    const double pct = state == u"done" ? 100.0 : target > 0 ? std::min(100.0, num(job, "uploaded") * 100.0 / target) : 0.0;
    row->setText(ColProgress, formatPercent(pct) + QLatin1Char('%'));
    row->setData(ColProgress, Qt::UserRole, pct);
    QByteArray buckets;
    const int copies = std::max(1, int(num(job, "copies")));
    for (const QCborValue& v : job.value(QStringLiteral("volumes")).toArray())
        buckets.append(share(v.toMap(), copies));
    setBar(row, buckets, pct, state == u"done", state == u"paused", state != u"failed");

    QString status = stateText(state);
    QStringList to;
    for (const QCborValue& r : job.value(QStringLiteral("running")).toArray())
        if (const QString h = str(r.toMap(), "host"); !to.contains(h))
            to << h;
    if (!to.isEmpty())
        status = tr("Uploading to %1").arg(to.join(QStringLiteral(", ")));
    // a finished one needs no files: only an upload waits for its disk
    if (const QString gone = str(job, "missing"); !gone.isEmpty() && state != u"done")
        status = tr("Files missing: %1 is not available").arg(QDir::toNativeSeparators(gone));
    row->setText(ColStatus, status);
    row->setToolTip(ColStatus, status);

    const double speed = num(job, "speed");
    row->setText(ColSpeed, speed > 0 && !to.isEmpty() ? formatByteRate(speed) : QString());
    row->setData(ColSpeed, Qt::UserRole, to.isEmpty() ? 0.0 : speed);

    QStringList hosts;
    for (const QCborValue& h : job.value(QStringLiteral("hosts")).toArray())
        hosts << h.toString();
    row->setText(ColHosters, hosts.join(QStringLiteral(", ")));
    row->setData(ColHosters, kHostsRole, hosts);
    row->setToolTip(ColHosters, tr("%n copy(ies) of each volume", nullptr, int(num(job, "copies"))));
    const QString mode = str(job, "mode");
    row->setText(ColFormat, mode == u"sealed" ? tr("Sealed") : mode == u"original" ? tr("Original file") : tr("Zip"));
    row->setText(ColAdded, when(num(job, "created")));
    row->setData(ColAdded, Qt::UserRole, num(job, "created"));

    QStringList note;
    if (const QString e = str(job, "error"); !e.isEmpty())
        note << e;
    if (job.value(QStringLiteral("auto")).toBool())
        note << tr("automatic (%1)").arg(str(job, "why"));
    if (m_keep.contains(str(job, "md4")))
        note << tr("kept on hosters");
    if (job.value(QStringLiteral("withdrawn")).toBool())
        note << tr("links withdrawn");
    else if (job.value(QStringLiteral("published")).toBool())
        note << tr("links published");
    if (const double done = num(job, "doneAt"); done > 0)
        note << tr("complete %1").arg(when(done));
    row->setText(ColNote, note.join(QStringLiteral("; ")));
    row->setToolTip(ColNote, row->text(ColNote));
}

void HosterUploadsPanel::fillVolumes(QTreeWidgetItem* row, const QCborMap& job)
{
    const QCborArray volumes = job.value(QStringLiteral("volumes")).toArray();
    const QCborArray running = job.value(QStringLiteral("running")).toArray();
    const int copies = std::max(1, int(num(job, "copies")));
    // one volume and the job's name: the job row says it all
    const bool single = volumes.size() == 1 && str(volumes.first().toMap(), "name") == str(job, "name");
    const qsizetype want = single ? 0 : volumes.size();
    while (row->childCount() > want)
        delete row->takeChild(row->childCount() - 1);
    for (qsizetype i = 0; i < want; ++i) {
        const QCborMap v = volumes.at(i).toMap();
        QTreeWidgetItem* child = i < row->childCount() ? row->child(int(i)) : new UploadRow(row);
        child->setData(ColName, kJobIdRole, str(job, "id"));
        child->setData(ColName, kVolumeRole, int(i));
        const QString name = str(v, "name");
        child->setText(ColName, name);
        child->setIcon(ColName, fileTypeIconForName(name));
        child->setText(ColSize, formatByteSize(num(v, "size")));
        child->setData(ColSize, Qt::UserRole, num(v, "size"));

        QStringList live, offline, urls;
        for (const QCborValue& lv : v.value(QStringLiteral("links")).toArray()) {
            const QCborMap l = lv.toMap();
            (l.value(QStringLiteral("offline")).toBool() ? offline : live) << str(l, "host");
            urls << str(l, "url");
        }
        const double pct = std::min(100.0, static_cast<double>(live.size()) * 100.0 / copies);
        child->setText(ColProgress, formatPercent(pct) + QLatin1Char('%'));
        child->setData(ColProgress, Qt::UserRole, pct);
        const QString state = str(job, "state");
        setBar(child, QByteArray(1, share(v, copies)), pct, live.size() >= copies, state == u"paused", state != u"failed");

        QStringList to;
        for (const QCborValue& r : running)
            if (r.toMap().value(QStringLiteral("volume")).toInteger() == i)
                to << str(r.toMap(), "host");
        child->setText(ColStatus, !to.isEmpty() ? tr("Uploading to %1").arg(to.join(QStringLiteral(", ")))
                                                : tr("%1 of %2 copies").arg(live.size()).arg(copies));
        QString hosts = live.join(QStringLiteral(", "));
        if (!offline.isEmpty())
            hosts += (hosts.isEmpty() ? QString() : QStringLiteral(", ")) + tr("%1 (offline)").arg(offline.join(QStringLiteral(", ")));
        child->setText(ColHosters, hosts);
        QStringList labels = live;
        for (const QString& h : std::as_const(offline))
            labels << tr("%1 (offline)").arg(h);
        child->setData(ColHosters, kHostsRole, live + offline);
        child->setData(ColHosters, kHostLabelsRole, labels);
        child->setToolTip(ColHosters, urls.join(QLatin1Char('\n')));

        QStringList refused;
        const QCborMap r = v.value(QStringLiteral("refused")).toMap();
        for (auto it = r.begin(); it != r.end(); ++it)
            refused << QStringLiteral("%1: %2").arg(it.key().toString(), it.value().toString());
        child->setText(ColNote, refused.isEmpty() ? QString() : tr("refused by %1").arg(refused.join(QStringLiteral(", "))));
        child->setToolTip(ColNote, child->text(ColNote));
    }
}

void HosterUploadsPanel::createSidebar()
{
    auto* bar = m_sidebar = new ActionSidebar(QStringLiteral("hoster"), this);
    m_pauseAction = bar->add("Pause.ico", tr("&Pause"), this, [this] { act(QStringLiteral("pause")); });
    m_resumeAction = bar->add("Start.ico", tr("&Resume"), this, [this] { act(QStringLiteral("resume")); });
    m_retryAction = bar->add("Restore.ico", tr("Re&try"), this, [this] { act(QStringLiteral("retry")); });
    m_cancelAction = bar->add("Stop.ico", tr("&Cancel"), this, [this] { act(QStringLiteral("cancel")); });
    bar->addSeparator();
    m_copyAction = bar->add("Copy.ico", tr("&Copy Links"), this, &HosterUploadsPanel::copyLinks);
    m_openAction = bar->add("Web.ico", tr("&Open in Browser"), this, &HosterUploadsPanel::openLinks);
    bar->addSeparator();
    m_removeAction = bar->add("Delete.ico", tr("Remove from &List"), this, [this] { act(QStringLiteral("remove")); });
    m_deleteAction = bar->add("DeleteAll.ico", tr("&Delete at Hosters..."), this, [this] { act(QStringLiteral("deleteRemote")); });
}

void HosterUploadsPanel::updateActions()
{
    const QList<QCborMap> jobs = selectedJobs();
    const auto any = [&jobs](auto pred) { return std::ranges::any_of(jobs, pred); };
    const bool active = any([](const QCborMap& j) { return isActive(str(j, "state")); });
    const bool paused = any([](const QCborMap& j) { return str(j, "state") == u"paused"; });
    const bool failed = any([](const QCborMap& j) { return str(j, "state") == u"failed"; });
    const bool hasLinks = any([](const QCborMap& j) { return !linksOf(j).isEmpty(); });
    m_pauseAction->setEnabled(active);
    m_resumeAction->setEnabled(paused);
    m_retryAction->setEnabled(failed || paused);
    m_cancelAction->setEnabled(active || paused);
    m_copyAction->setEnabled(hasLinks);
    m_openAction->setEnabled(hasLinks);
    m_removeAction->setEnabled(!jobs.isEmpty());
    m_deleteAction->setEnabled(hasLinks);
}

void HosterUploadsPanel::showContextMenu(const QPoint& pos)
{
    const QList<QCborMap> jobs = selectedJobs();
    updateActions();
    QMenu menu(this);
    menu.addActions({m_pauseAction, m_resumeAction, m_retryAction, m_cancelAction});
    menu.addSeparator();
    auto* keep = menu.addAction(tr("&Keep on Hosters"));
    keep->setCheckable(true);
    keep->setToolTip(tr("Automatic uploads keep these files at the hosters"));
    keep->setChecked(!jobs.isEmpty() && std::ranges::all_of(jobs, [this](const QCborMap& j) { return m_keep.contains(str(j, "md4")); }));
    keep->setEnabled(!jobs.isEmpty());
    connect(keep, &QAction::triggered, this, [this](bool on) { setKeep(on); });
    menu.addSeparator();
    menu.addActions({m_copyAction, m_openAction});
    menu.addSeparator();
    menu.addActions({m_removeAction, m_deleteAction});
    menu.addSeparator();
    menu.addAction(QIcon(), tr("Re&fresh"), this, &HosterUploadsPanel::refresh);
    m_sidebar->addShowAction(&menu);
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}

void HosterUploadsPanel::act(const QString& action)
{
    const QStringList ids = selectedJobIds();
    if (ids.isEmpty() || !m_ipc)
        return;
    if (action == u"remove"
        && QMessageBox::question(this, tr("Remove from List"),
                                 tr("Remove %n upload(s) from the list? The files stay at the hosters; their links are no longer "
                                    "published.", nullptr, int(ids.size())),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes)
        return;
    if (action == u"deleteRemote"
        && QMessageBox::warning(this, tr("Delete at Hosters"),
                                tr("Delete the files of %n upload(s) at the hosters and remove them from the list? This cannot "
                                   "be undone.", nullptr, int(ids.size())),
                                QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
               != QMessageBox::Yes)
        return;
    for (const QString& id : ids) {
        IpcMessage msg(IpcMsgType::HosterUploadAction);
        msg.append(id);
        msg.append(action);
        m_ipc->sendRequest(std::move(msg), [self = QPointer<HosterUploadsPanel>(this)](const IpcMessage& resp) {
            if (!self)
                return;
            if (resp.type() != IpcMsgType::Result || !resp.fieldBool(0))
                AsyncMessageBox::warning(self, tr("Hoster uploads"), resp.fieldMap(1).value(QStringLiteral("error")).toString());
            self->refresh();
        });
    }
}

void HosterUploadsPanel::setKeep(bool keep)
{
    if (!m_ipc)
        return;
    QCborArray md4s;
    for (const QCborMap& j : selectedJobs())
        md4s.append(str(j, "md4"));
    if (md4s.isEmpty())
        return;
    IpcMessage msg(IpcMsgType::SetHosterUploadKeep);
    msg.append(md4s);
    msg.append(keep);
    m_ipc->sendRequest(std::move(msg), [self = QPointer<HosterUploadsPanel>(this)](const IpcMessage&) {
        if (self)
            self->refresh();
    });
}

void HosterUploadsPanel::copyLinks()
{
    if (const QStringList urls = selectedLinks(); !urls.isEmpty())
        Clipboard::setText(urls.join(QLatin1Char('\n')));
}

void HosterUploadsPanel::openLinks()
{
    const QStringList urls = selectedLinks();
    // a job of many volumes would open a tab each: ask first
    constexpr qsizetype kAskAbove = 5;
    if (urls.size() > kAskAbove
        && QMessageBox::question(this, tr("Open in Browser"), tr("Open %n link(s) in the browser?", nullptr, int(urls.size())),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes)
               != QMessageBox::Yes)
        return;
    for (const QString& u : urls)
        if (const QUrl url(u); url.isValid() && (url.scheme() == u"https" || url.scheme() == u"http"))
            QDesktopServices::openUrl(url);
}

QStringList HosterUploadsPanel::selectedLinks() const
{
    QStringList urls;
    for (QTreeWidgetItem* row : m_tree->selectedItems()) {
        const QCborMap job = m_jobs.value(row->data(ColName, kJobIdRole).toString());
        const int volume = row->data(ColName, kVolumeRole).toInt();
        if (volume < 0) {
            urls << linksOf(job);
            continue;
        }
        const QCborMap v = job.value(QStringLiteral("volumes")).toArray().at(volume).toMap();
        for (const QCborValue& l : v.value(QStringLiteral("links")).toArray())
            if (!l.toMap().value(QStringLiteral("offline")).toBool())
                urls << str(l.toMap(), "url");
    }
    urls.removeDuplicates();
    return urls;
}

QStringList HosterUploadsPanel::selectedJobIds() const
{
    QStringList ids;
    QSet<QString> seen;   // a long selection: no search of the list per row
    for (QTreeWidgetItem* row : m_tree->selectedItems())
        if (const QString id = row->data(ColName, kJobIdRole).toString(); !id.isEmpty() && !seen.contains(id)) {
            seen.insert(id);
            ids << id;
        }
    return ids;
}

QList<QCborMap> HosterUploadsPanel::selectedJobs() const
{
    QList<QCborMap> out;
    for (const QString& id : selectedJobIds())
        if (const auto it = m_jobs.constFind(id); it != m_jobs.cend())
            out << *it;
    return out;
}

} // namespace eMule

#endif // EMULE_HAVE_HOSTER_UPLOAD
