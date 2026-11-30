#include "pch.h"

/// @file ArchivePreviewPage.cpp
/// @brief The Archive Preview tab of a torrent or a Usenet release.

#include "dialogs/ArchivePreviewPage.h"

#include "app/IpcClient.h"
#include "dialogs/ArchivePreviewPanel.h"
#include "prefs/Preferences.h"
#include "utils/IpcFeedback.h"

#include <QCborArray>
#include <QComboBox>
#include <QDesktopServices>
#include <QPointer>
#include <QSignalBlocker>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

namespace {

/// the archive's headers asked for again
constexpr int kRetryMs = 3000;

[[nodiscard]] QList<qint64> gapPairs(const QCborMap& map)
{
    QList<qint64> gaps;
    for (const QCborValue& v : map.value(QStringLiteral("gaps")).toArray())
        gaps << v.toInteger();
    return gaps;
}

} // namespace

ArchivePreviewPage::ArchivePreviewPage(IpcClient* ipc, Ipc::IpcMsgType preview, Ipc::IpcMsgType recover,
                                       QWidget* parent)
    : QWidget(parent)
    , m_ipc(ipc)
    , m_previewType(preview)
    , m_recoverType(recover)
{
    auto* layout = new QVBoxLayout(this);
    m_files = new QComboBox(this);
    m_files->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    layout->addWidget(m_files);
    m_panel = new ArchivePreviewPanel(this);
    m_panel->setUpdateHandler([this] { update(); });
    layout->addWidget(m_panel, 1);

    m_timer = new QTimer(this);
    m_timer->setSingleShot(true);
    m_timer->setInterval(kRetryMs);
    connect(m_timer, &QTimer::timeout, this, [this] {
        if (isVisible())
            update();
    });
    connect(m_files, &QComboBox::currentIndexChanged, this, [this] {
        m_wanted = m_files->currentData().toInt();
        update();
    });
    connect(m_panel, &ArchivePreviewPanel::scanFinished, this, [this] {
        if (m_panel->needsData())
            m_panel->setStatusText(tr("Waiting for the archive's table of contents..."));
        else if (!m_waiting)
            return;
        m_timer->start();
    });
    connect(m_panel, &ArchivePreviewPanel::previewFileRequested, this, &ArchivePreviewPage::createPreviewFile);
}

void ArchivePreviewPage::setSubject(const QString& id)
{
    if (id == m_id)
        return;
    m_id = id;
    m_wanted = -1;
    m_asked = false;
    m_waiting = false;
    m_shown.clear();
    m_timer->stop();
    {
        const QSignalBlocker block(m_files);
        m_files->clear();
    }
    m_panel->setFile({}, 0);
}

void ArchivePreviewPage::setFiles(const QList<std::pair<QString, int>>& files)
{
    bool same = files.size() == m_files->count();
    for (int i = 0; same && i < files.size(); ++i)
        same = m_files->itemData(i).toInt() == files.at(i).second && m_files->itemText(i) == files.at(i).first;
    if (same)
        return;
    const QSignalBlocker block(m_files);
    const int wanted = m_wanted >= 0 ? m_wanted : m_files->currentData().toInt();
    m_files->clear();
    for (const auto& [name, index] : files)
        m_files->addItem(name, index);
    m_files->setCurrentIndex(files.isEmpty() ? -1 : std::max(0, m_files->findData(wanted)));
}

bool ArchivePreviewPage::hasFiles() const
{
    return m_files->count() > 0 || m_wanted >= 0;
}

void ArchivePreviewPage::showFile(int fileIndex)
{
    m_wanted = fileIndex;
    m_timer->stop();
    if (const int at = m_files->findData(fileIndex); at >= 0) {
        const QSignalBlocker block(m_files);
        m_files->setCurrentIndex(at);
    }
    update();
}

void ArchivePreviewPage::activate()
{
    if (m_waiting || m_panel->needsData())
        m_timer->start();   // stopped while the tab was hidden
    else if (!m_asked && thePrefs.autoArchivePreviewStart())
        update();   // else: the Update button
}

void ArchivePreviewPage::setPreview(const QCborMap& preview)
{
    const bool complete = preview.value(QStringLiteral("complete")).toBool();
    QList<ArchivePreviewPanel::Volume> volumes;
    for (const QCborValue& v : preview.value(QStringLiteral("volumes")).toArray()) {
        const QCborMap m = v.toMap();
        volumes.append({m.value(QStringLiteral("path")).toString(), m.value(QStringLiteral("size")).toInteger(),
                        gapPairs(m)});
    }
    QString path = preview.value(QStringLiteral("path")).toString();
    if (!volumes.isEmpty()) {
        // any one that is here: the panel scans the set
        const auto here = std::ranges::find_if(volumes, [](const auto& v) { return !v.path.isEmpty(); });
        path = here != volumes.end() ? here->path : preview.value(QStringLiteral("name")).toString();
    }
    const QString shown = QStringLiteral("%1/%2").arg(preview.value(QStringLiteral("index")).toInteger())
                              .append(volumes.isEmpty() ? path : QString());
    if (shown != m_shown) {
        m_shown = shown;
        m_panel->setFile(path, static_cast<uint64_t>(preview.value(QStringLiteral("size")).toInteger()));
    }
    m_waiting = preview.value(QStringLiteral("waiting")).toBool();
    if (preview.value(QStringLiteral("skipped")).toBool()) {
        m_waiting = false;
        m_timer->stop();
        m_panel->setVolumes({}, false, false);
        m_panel->setPartFile({}, false);
        m_panel->clear();
        m_panel->setStatusText(tr("This file is not selected for download."));
        return;
    }
    m_panel->setPartFile(gapPairs(preview), !complete && preview.value(QStringLiteral("canRecover")).toBool());
    m_panel->setVolumes(volumes, preview.value(QStringLiteral("joined")).toBool(),
                        preview.value(QStringLiteral("listed")).toBool());
    m_panel->startScan();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void ArchivePreviewPage::update()
{
    const int index = currentIndex();
    if (index < 0 || !m_ipc || !m_ipc->isConnected())
        return;
    if (!m_ipc->isLocalConnection()) {
        m_panel->setStatusText(tr("An archive can only be listed when the core runs on this computer."));
        return;
    }
    m_asked = true;
    Ipc::IpcMessage msg(m_previewType);
    msg.append(m_id);
    msg.append(qint64(index));
    msg.append(true);
    m_ipc->sendRequest(std::move(msg), [self = QPointer(this), id = m_id, index](const Ipc::IpcMessage& resp) {
        if (!self || self->m_id != id || self->currentIndex() != index)
            return;
        if (!resp.isValid() || resp.type() == Ipc::IpcMsgType::Error || !resp.fieldBool(0)) {
            self->m_panel->setStatusText(tr("The file is not available yet."));
            return;
        }
        self->setPreview(resp.fieldMap(1));
    });
}

void ArchivePreviewPage::createPreviewFile()
{
    const int index = currentIndex();
    if (index < 0 || !m_ipc || !m_ipc->isConnected())
        return;
    Ipc::IpcMessage msg(m_recoverType);
    msg.append(m_id);
    msg.append(qint64(index));
    m_ipc->sendRequest(std::move(msg), [self = QPointer(this)](const Ipc::IpcMessage& resp) {
        if (!self || !IpcFeedback::checkOrWarn(resp, self, tr("Archive Preview")))
            return;
        QDesktopServices::openUrl(QUrl::fromLocalFile(resp.fieldString(1)));
    });
}

int ArchivePreviewPage::currentIndex() const
{
    if (m_wanted >= 0)
        return m_wanted;
    return m_files->count() > 0 ? m_files->currentData().toInt() : -1;
}

} // namespace eMule
