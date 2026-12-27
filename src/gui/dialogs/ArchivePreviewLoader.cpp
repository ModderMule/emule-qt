#include "pch.h"

/// @file ArchivePreviewLoader.cpp
/// @brief Fills an ArchivePreviewPanel — see ArchivePreviewLoader.h.

#include "dialogs/ArchivePreviewLoader.h"

#include "app/IpcClient.h"
#include "archive/ArchiveListing.h"
#include "dialogs/ArchivePreviewPanel.h"
#include "prefs/Preferences.h"
#include "utils/ArchivePreviewFile.h"
#include "utils/FileMissingNotice.h"
#include "utils/IpcFeedback.h"

#include <QCborArray>
#include <QEvent>
#include <QFileInfo>
#include <QTimer>

#include <algorithm>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

/// the archive's headers asked for again
constexpr int kRetryMs = 3000;

} // namespace

ArchivePreviewLoader::ArchivePreviewLoader(ArchivePreviewPanel* panel, IpcClient* ipc)
    : QObject(panel)
    , m_panel(panel)
    , m_ipc(ipc)
{
    m_panel->setUpdateHandler([this] { load(); });
    m_timer = new QTimer(this);
    m_timer->setSingleShot(true);
    m_timer->setInterval(kRetryMs);
    connect(m_timer, &QTimer::timeout, this, [this] {
        if (m_panel->isVisible())
            load();
    });
    connect(m_panel, &ArchivePreviewPanel::scanFinished, this, &ArchivePreviewLoader::scanned);
    connect(m_panel, &ArchivePreviewPanel::previewFileRequested, this, [this] {
        ArchivePreviewFile::createAndOpen(m_ipc, m_kind, m_id, m_index, remoteDisk(), m_panel);
    });
    // the core unpacks: its files may not be here
    m_panel->setExtractable(true);
    connect(m_panel, &ArchivePreviewPanel::extractRequested, this, [this](const QStringList& entries, int leftOut) {
        if (m_id.isEmpty() || !IpcFeedback::requireConnection(m_ipc, tr("Extract")))
            return;
        ArchivePreviewFile::extract(m_ipc, {.kind = m_kind, .id = m_id, .index = m_index, .archiveName = m_name,
                                            .entries = entries, .leftOut = leftOut},
                                    remoteDisk(), m_panel);
    });
}

void ArchivePreviewLoader::setSubject(const QString& kind, const QString& id, int index)
{
    if (kind == m_kind && id == m_id && index == m_index)
        return;
    m_kind = kind;
    m_id = id;
    m_index = index;
    m_asked = false;
    m_waiting = false;
    m_notHere = false;
    m_name.clear();
    m_shown.clear();
    m_timer->stop();
}

void ArchivePreviewLoader::load()
{
    m_timer->stop();
    if (!m_ipc || !m_ipc->isConnected() || m_id.isEmpty()) {
        m_panel->startScan();
        return;
    }
    m_asked = true;
    request(remoteDisk());
}

void ArchivePreviewLoader::activate()
{
    if (!m_passive && (m_waiting || m_panel->needsData()))
        m_timer->start();   // stopped while the tab was hidden
    else if (!m_asked && thePrefs.autoArchivePreviewStart())
        load();   // else: the Update button
}

void ArchivePreviewLoader::setActivateOnShow()
{
    m_panel->installEventFilter(this);
}

void ArchivePreviewLoader::apply(const QCborMap& reply)
{
    const ArchiveSource source = ArchiveSource::fromCbor(reply);
    m_waiting = source.waiting && !source.skipped;
    m_name = source.name;
    const bool scannedThere = reply.contains(QStringLiteral("listing"));
    // any one that is here: the panel scans the set
    const auto here = std::ranges::find_if(source.volumes, [](const auto& v) { return !v.path.isEmpty(); });
    const QString path = here != source.volumes.end() ? here->path : source.single ? QString() : source.name;
    const QString shown = QStringLiteral("%1/%2").arg(QString::number(source.index),
                                                      source.single ? path : QString());
    if (shown != m_shown) {
        m_shown = shown;
        m_panel->setFile(path, static_cast<uint64_t>(source.size));
    }
    if (source.skipped) {
        m_timer->stop();
        m_panel->setVolumes({}, false, false);
        m_panel->setPartFile({}, false);
        m_panel->clear();
        m_panel->setStatusText(tr("This file is not selected for download."));
        return;
    }
    const bool canRecover = !source.complete && source.canRecover && !m_passive;
    if (scannedThere) {
        m_panel->setVolumes({}, false, false);
        m_panel->setPartFile({}, canRecover);
        m_panel->setListing(ArchiveListing::fromCbor(reply.value(QStringLiteral("listing")).toMap()));
        return;
    }
    m_panel->setPartFile(source.single ? source.volumes.value(0).gapPairs : QList<qint64>(), canRecover);
    m_panel->setVolumes(source.single ? QList<ArchiveVolume>() : source.volumes, source.joined, source.listed);
    m_panel->startScan();
}

bool ArchivePreviewLoader::remoteDisk() const
{
    return m_notHere || (m_ipc && !m_ipc->isLocalConnection());
}

bool ArchivePreviewLoader::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_panel && event->type() == QEvent::Show)
        activate();
    return QObject::eventFilter(watched, event);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void ArchivePreviewLoader::scanned()
{
    if (!m_asked || m_id.isEmpty() || m_passive)
        return;
    if (m_kind == QLatin1StringView("ed2k") || m_kind == QLatin1StringView("ed3k")) {
        // only what Download seeking fetches changes by itself
        if (!m_waiting || m_panel->listedWhole())
            return;
        if (m_panel->needsData())
            m_panel->setStatusText(tr("Waiting for the archive's table of contents..."));
    } else if (m_panel->needsData()) {
        m_panel->setStatusText(tr("Waiting for the archive's table of contents..."));
    } else if (!m_waiting) {
        return;
    }
    m_timer->start();
}

void ArchivePreviewLoader::request(bool scan)
{
    IpcMessage msg(IpcMsgType::GetArchiveListing);
    msg.append(m_kind);
    msg.append(m_id);
    msg.append(qint64(m_index));
    msg.append(!m_passive);
    msg.append(scan);
    QCborArray wanted;
    for (const auto& [from, to] : m_panel->wanted()) {
        wanted.append(from);
        wanted.append(to);
    }
    msg.append(wanted);
    m_ipc->sendRequest(std::move(msg), [self = QPointer(this), kind = m_kind, id = m_id, index = m_index,
                                        scan](const IpcMessage& resp) {
        if (!self || self->m_kind != kind || self->m_id != id || self->m_index != index)
            return;
        if (resp.type() == IpcMsgType::Error && resp.fieldInt(0) == 410) {
            self->m_panel->setStatusText(tr("The file can't be found. It was moved or deleted."));
            showFileMissing(self->m_panel, {});
            return;
        }
        if (!resp.isValid() || resp.type() == IpcMsgType::Error || !resp.fieldBool(0)) {
            self->m_panel->setStatusText(tr("The file is not available yet."));
            return;
        }
        const QCborMap reply = resp.fieldMap(1);
        if (!scan) {
            const ArchiveSource source = ArchiveSource::fromCbor(reply);
            const auto named = [](const ArchiveVolume& v) { return !v.path.isEmpty(); };
            if (!source.skipped && std::ranges::any_of(source.volumes, named)) {
                QStringList paths;
                for (const ArchiveVolume& v : source.volumes)
                    paths << v.path;
                findLocalFile(self, paths, [self, kind, id, index, reply](const QString& found) {
                    if (self->m_kind != kind || self->m_id != id || self->m_index != index)
                        return;
                    if (!found.isEmpty()) {
                        self->apply(reply);
                        return;
                    }
                    self->m_notHere = true;
                    self->request(true);
                });
                return;
            }
        }
        self->apply(reply);
    });
}

} // namespace eMule
