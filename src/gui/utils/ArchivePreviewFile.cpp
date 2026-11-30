#include "pch.h"

/// @file ArchivePreviewFile.cpp
/// @brief "Create preview file" — see ArchivePreviewFile.h.

#include "utils/ArchivePreviewFile.h"

#include "app/IpcClient.h"
#include "utils/IpcFeedback.h"
#include "utils/StringUtils.h"

#include <QCborMap>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QPointer>
#include <QProgressDialog>
#include <QTemporaryDir>
#include <QUrl>
#include <QWidget>

#include <algorithm>

namespace eMule::ArchivePreviewFile {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

constexpr qint64 kChunk = 1024 * 1024;
/// chunks asked for at a time: the round trip must not set the speed
constexpr int kInFlight = 4;
constexpr qint64 kAskAbove = 500 * 1024 * 1024;

[[nodiscard]] QString title()
{
    return QCoreApplication::translate("ArchivePreviewFile", "Archive Preview");
}

/// A folder of its own under one that goes when this program ends
[[nodiscard]] QString makeFolder()
{
    static QTemporaryDir s_root(QDir::temp().filePath(QStringLiteral("eMuleQt-preview-XXXXXX")));
    static int s_next = 0;
    const QString name = QString::number(++s_next);
    QDir dir(s_root.path());
    return s_root.isValid() && dir.mkdir(name) ? dir.filePath(name) : QString();
}

/// One copy on its way here: dropped at the core whatever happens
class Transfer : public QObject {
public:
    Transfer(IpcClient* ipc, const QString& id, qint64 size, const QString& path, QWidget* window)
        : QObject(window)
        , m_ipc(ipc)
        , m_window(window)
        , m_id(id)
        , m_size(size)
        , m_file(path)
    {
    }

    ~Transfer() override
    {
        drop();
        if (!m_done) {
            m_file.close();
            m_file.remove();
        }
    }

    void start()
    {
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(m_file.fileName())));
            return;
        }
        m_progress = new QProgressDialog(QCoreApplication::translate("ArchivePreviewFile", "Getting the preview file from the core..."), QCoreApplication::translate("ArchivePreviewFile", "Cancel"), 0, 1000,
                                         m_window);
        m_progress->setWindowTitle(title());
        m_progress->setWindowModality(Qt::WindowModal);
        m_progress->setAutoClose(false);
        m_progress->setAutoReset(false);
        m_progress->setMinimumDuration(500);
        QObject::connect(m_progress, &QProgressDialog::canceled, this, [this] { end(); });
        m_progress->setValue(0);
        pump();
    }

private:
    void pump()
    {
        while (m_inFlight < kInFlight && m_next < m_size) {
            const qint64 offset = m_next;
            const qint64 length = std::min(kChunk, m_size - offset);
            m_next += length;
            ask(offset, length);
            if (m_ended)
                return;
        }
        if (m_inFlight == 0 && m_next >= m_size)
            finish();
    }

    void ask(qint64 offset, qint64 length)
    {
        if (!m_ipc || !m_ipc->isConnected()) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "The connection to the core was lost."));
            return;
        }
        ++m_inFlight;
        IpcMessage msg(IpcMsgType::ReadStream);
        msg.append(m_id);
        msg.append(offset);
        msg.append(length);
        m_ipc->sendRequest(std::move(msg), [self = QPointer(this), offset, length](const IpcMessage& r) {
            if (self && !self->m_ended)
                self->take(offset, length, r);
        });
    }

    void take(qint64 offset, qint64 length, const IpcMessage& r)
    {
        --m_inFlight;
        const QByteArray data = r.isValid() && r.fieldBool(0)
            ? r.fieldMap(1).value(QStringLiteral("data")).toByteArray() : QByteArray();
        if (data.isEmpty() || data.size() > length) {
            fail(r.isValid() ? QCoreApplication::translate("ArchivePreviewFile", "The core no longer has the preview file.")
                             : QCoreApplication::translate("ArchivePreviewFile", "The connection to the core was lost."));
            return;
        }
        if (!m_file.seek(offset) || m_file.write(data) != data.size()) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(m_file.fileName())));
            return;
        }
        m_got += data.size();
        m_progress->setValue(int(m_got * 1000 / m_size));   // may run events: canceled
        if (m_ended)
            return;
        if (data.size() < length)
            ask(offset + data.size(), length - data.size());
        if (!m_ended)
            pump();
    }

    void finish()
    {
        m_done = m_file.flush();
        m_file.close();
        const QString path = m_file.fileName();
        if (!m_done) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(path)));
            return;
        }
        end();
        if (!opener()(path))
            QMessageBox::warning(m_window, title(), QCoreApplication::translate("ArchivePreviewFile", "No program is set up to open %1.")
                                                        .arg(QDir::toNativeSeparators(path)));
    }

    void fail(const QString& why)
    {
        const QPointer<QWidget> window = m_window;
        end();
        QMessageBox::warning(window, title(), why);
    }

    void end()
    {
        if (m_ended)
            return;
        m_ended = true;
        drop();
        if (m_progress) {
            m_progress->hide();
            m_progress->deleteLater();
        }
        deleteLater();
    }

    void drop()
    {
        if (m_id.isEmpty() || !m_ipc || !m_ipc->isConnected())
            return;
        IpcMessage msg(IpcMsgType::DropArchiveCopy);
        msg.append(m_id);
        m_ipc->sendRequest(std::move(msg));
        m_id.clear();
    }

    QPointer<IpcClient> m_ipc;
    QPointer<QWidget> m_window;
    QString m_id;
    qint64 m_size = 0;
    qint64 m_next = 0;
    qint64 m_got = 0;
    int m_inFlight = 0;
    QFile m_file;
    QPointer<QProgressDialog> m_progress;
    bool m_ended = false;
    bool m_done = false;
};

void fetch(IpcClient* ipc, const QCborMap& copy, QWidget* parent)
{
    const QString id = copy.value(QStringLiteral("id")).toString();
    const qint64 size = copy.value(QStringLiteral("size")).toInteger();
    const QString name = localName(copy.value(QStringLiteral("name")).toString());
    const auto drop = [&] {
        IpcMessage msg(IpcMsgType::DropArchiveCopy);
        msg.append(id);
        ipc->sendRequest(std::move(msg));
    };
    if (id.isEmpty() || size <= 0 || name.isEmpty())
        return drop();
    if (size > kAskAbove) {
        const QPointer<IpcClient> guard = ipc;
        const QPointer<QWidget> window = parent;
        const bool yes = QMessageBox::question(parent, title(),
            QCoreApplication::translate("ArchivePreviewFile", "The preview file has %1. Get it from the core?").arg(formatByteSize(quint64(size))))
            == QMessageBox::Yes;
        if (!guard || !guard->isConnected())
            return;
        if (!yes || !window)
            return drop();
    }
    const QString folder = makeFolder();
    if (folder.isEmpty()) {
        drop();
        QMessageBox::warning(parent, title(), QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(QDir::tempPath())));
        return;
    }
    (new Transfer(ipc, id, size, QDir(folder).filePath(name), parent))->start();
}

} // namespace

void createAndOpen(IpcClient* ipc, const QString& kind, const QString& id, int index, bool remoteDisk, QWidget* parent)
{
    if (!ipc || !ipc->isConnected() || !parent)
        return;
    IpcMessage msg(IpcMsgType::CreateArchivePreview);
    msg.append(kind);
    msg.append(id);
    msg.append(qint64(index));
    msg.append(remoteDisk);
    ipc->sendRequest(std::move(msg), [ipc, window = QPointer(parent), kind, id, index, remoteDisk](const IpcMessage& resp) {
        if (!window || !IpcFeedback::checkOrWarn(resp, window, title()))
            return;
        if (remoteDisk) {
            fetch(ipc, resp.fieldMap(2), window);
            return;
        }
        const QString path = resp.fieldString(1);
        if (!QFileInfo::exists(path)) {   // a loopback core in a container: not this disk
            createAndOpen(ipc, kind, id, index, true, window);
            return;
        }
        (void)opener()(path);
    });
}

QString localName(const QString& coreName)
{
    QString name = QFileInfo(QString(coreName).replace(u'\\', u'/')).fileName();
    for (QChar& c : name)
        if (c < u' ' || QStringLiteral("<>:\"|?*").contains(c))
            c = u'_';
    // the core's word alone must not open a program
    static const QStringList known{QStringLiteral("zip"), QStringLiteral("rar"), QStringLiteral("ace"), QStringLiteral("iso")};
    return known.contains(QFileInfo(name).suffix().toLower()) ? name : QString();
}

std::function<bool(const QString& path)>& opener()
{
    static std::function<bool(const QString&)> s_opener = [](const QString& path) {
        return QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    };
    return s_opener;
}

} // namespace eMule::ArchivePreviewFile
