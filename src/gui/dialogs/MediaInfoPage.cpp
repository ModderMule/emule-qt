#include "pch.h"

/// @file MediaInfoPage.cpp
/// @brief The Media Info tab of a torrent, a Usenet release or a hoster link.

#include "dialogs/MediaInfoPage.h"

#include "app/IpcClient.h"
#include "controls/ContentScrollArea.h"
#include "dialogs/MediaInfoPanel.h"
#include "media/MediaInfo.h"

#include <QCborArray>
#include <QComboBox>
#include <QPointer>
#include <QSignalBlocker>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

/// the file's start asked for again
constexpr int kRetryMs = 3000;

[[nodiscard]] MediaInfo infoFrom(const QCborMap& reply)
{
    using Kind = MediaTrack::Kind;
    MediaInfo info;
    info.fileFormat = reply.value(QStringLiteral("format")).toString();
    info.lengthSec = reply.value(QStringLiteral("length")).toDouble();
    info.lengthEstimated = reply.value(QStringLiteral("lengthEstimated")).toBool();
    const auto read = [&](const QString& key, Kind kind) {
        for (const QCborValue& v : reply.value(key).toArray()) {
            MediaTrack track = MediaTrack::fromCbor(v.toMap());
            track.kind = kind;   // the lists carry no type
            info.tracks.push_back(std::move(track));
        }
    };
    read(QStringLiteral("video"), Kind::Video);
    read(QStringLiteral("audio"), Kind::Audio);
    read(QStringLiteral("subtitles"), Kind::Subtitle);

    info.videoStreamCount = static_cast<int>(std::ranges::count(info.tracks, Kind::Video, &MediaTrack::kind));
    info.audioStreamCount = static_cast<int>(std::ranges::count(info.tracks, Kind::Audio, &MediaTrack::kind));
    if (const auto t = std::ranges::find(info.tracks, Kind::Video, &MediaTrack::kind); t != info.tracks.end()) {
        info.video.codecName = t->codec;
        info.video.bitRate = t->bitRate;
        info.video.width = t->width;
        info.video.height = t->height;
        info.video.frameRate = t->frameRate;
        info.video.aspectRatio = t->aspectRatio;
    }
    if (const auto t = std::ranges::find(info.tracks, Kind::Audio, &MediaTrack::kind); t != info.tracks.end()) {
        info.audio.codecName = t->codec;
        info.audio.avgBytesPerSec = t->bitRate / 8;
        info.audio.channels = t->channels;
        info.audio.sampleRate = t->sampleRate;
        info.audio.language = t->language;
    }
    return info;
}

} // namespace

MediaInfoPage::MediaInfoPage(IpcClient* ipc, const QString& kind, QWidget* parent)
    : QWidget(parent)
    , m_ipc(ipc)
    , m_kind(kind)
{
    auto* layout = new QVBoxLayout(this);
    m_files = new QComboBox(this);
    m_files->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_files->hide();
    layout->addWidget(m_files);
    m_panel = new MediaInfoPanel;
    auto* area = new ContentScrollArea(this);   // a film can have dozens of subtitles
    area->setWidget(m_panel);
    layout->addWidget(area, 1);

    m_retry = new QTimer(this);
    m_retry->setSingleShot(true);
    m_retry->setInterval(kRetryMs);
    connect(m_retry, &QTimer::timeout, this, [this] {
        if (isVisible())   // else: showEvent()
            load();
    });
    connect(m_files, &QComboBox::currentIndexChanged, this, [this] {
        m_picked = true;
        restart();
    });
}

void MediaInfoPage::setSubject(const QString& id)
{
    if (id == m_id)
        return;
    m_id = id;
    m_picked = false;
    {
        const QSignalBlocker block(m_files);
        m_files->clear();
    }
    m_files->hide();
    restart();
}

void MediaInfoPage::setFiles(const QList<std::pair<QString, int>>& files, int preferred)
{
    const bool had = hasFiles();
    const int before = m_files->currentData().toInt();
    const int wanted = m_picked ? before : preferred;
    bool same = files.size() == m_files->count();
    for (int i = 0; same && i < files.size(); ++i)
        same = m_files->itemData(i).toInt() == files.at(i).second && m_files->itemText(i) == files.at(i).first;
    {
        const QSignalBlocker block(m_files);
        if (!same) {
            m_files->clear();
            for (const auto& [name, index] : files)
                m_files->addItem(name, index);
        }
        int at = m_files->findData(wanted);
        if (at < 0) {
            m_picked = false;
            at = std::max(0, m_files->findData(preferred));
        }
        m_files->setCurrentIndex(files.isEmpty() ? -1 : at);
    }
    m_files->setVisible(files.size() > 1);
    if (had != hasFiles() || before != m_files->currentData().toInt())
        restart();
}

bool MediaInfoPage::hasFiles() const
{
    return m_files->count() > 0;
}

void MediaInfoPage::apply(const QCborMap& reply)
{
    const QString status = reply.value(QStringLiteral("status")).toString();
    m_done = status != u"insufficientData";
    if (status == u"ok") {
        m_panel->showInfo(infoFrom(reply));
    } else if (m_done) {
        m_panel->showMessage(tr("No media information available."));
    } else {
        m_panel->showMessage(reply.value(QStringLiteral("waiting")).toBool()
                                 ? tr("Waiting for the start of the file...")
                                 : tr("The start of the file is not here yet."));
        m_retry->start();
    }
}

void MediaInfoPage::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (!m_done)
        load();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void MediaInfoPage::restart()
{
    ++m_request;
    m_done = false;
    m_retry->stop();
    m_panel->clear();
    if (isVisible())
        load();
}

void MediaInfoPage::load()
{
    m_retry->stop();
    if (!m_ipc || !m_ipc->isConnected() || m_id.isEmpty() || !hasFiles())
        return;
    IpcMessage msg(IpcMsgType::GetMediaInfo);
    msg.append(m_kind);
    msg.append(m_id);
    msg.append(qint64(m_files->currentData().toInt()));
    msg.append(true);
    m_ipc->sendRequest(std::move(msg), [self = QPointer(this), request = ++m_request](const IpcMessage& resp) {
        if (!self || self->m_request != request)
            return;
        if (resp.isValid() && resp.type() != IpcMsgType::Error && resp.fieldBool(0)) {
            self->apply(resp.fieldMap(1));
            return;
        }
        // 406: the core says why; asked again when the tab is opened again
        const bool reason = resp.isValid() && resp.type() == IpcMsgType::Error && resp.fieldInt(0) == 406;
        self->m_panel->showMessage(reason ? resp.fieldString(1) : tr("The file is not available yet."));
    });
}

} // namespace eMule
