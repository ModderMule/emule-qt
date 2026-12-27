#include "pch.h"

/// @file ArchivePreviewFile.cpp
/// @brief "Create preview file" and "Extract" — see ArchivePreviewFile.h.

#include "utils/ArchivePreviewFile.h"

#include "utils/AsyncMessageBox.h"

#include "app/IpcClient.h"
#include "archive/ArchiveReader.h"
#include "utils/FileMissingNotice.h"
#include "utils/IpcFeedback.h"
#include "utils/OpenLocalPath.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QPointer>
#include <QProgressDialog>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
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

/// A file the core made for this client: ReadStream id, where it goes here
struct Item {
    QString id;
    qint64 size = 0;
    QString path;
};

/// Files on their way here, one after another: each dropped at the core whatever happens
class Transfer : public QObject {
public:
    using Done = std::function<void(const QStringList& paths)>;

    Transfer(IpcClient* ipc, QList<Item> items, const QString& label, QWidget* window, Done done)
        : QObject(window)
        , m_ipc(ipc)
        , m_window(window)
        , m_items(std::move(items))
        , m_label(label)
        , m_done(std::move(done))
    {
        for (const Item& item : std::as_const(m_items))
            m_total += item.size;
    }

    ~Transfer() override
    {
        dropRest();
        if (m_file.isOpen()) {
            m_file.close();
            m_file.remove();
        }
    }

    void start()
    {
        m_progress = new QProgressDialog(m_label, QCoreApplication::translate("ArchivePreviewFile", "Cancel"), 0, 1000, m_window);
        m_progress->setWindowTitle(title());
        m_progress->setWindowModality(Qt::WindowModal);
        m_progress->setAutoClose(false);
        m_progress->setAutoReset(false);
        m_progress->setMinimumDuration(500);
        QObject::connect(m_progress, &QProgressDialog::canceled, this, [this] { end(); });
        m_progress->setValue(0);
        next();
    }

private:
    [[nodiscard]] const Item& item() const { return m_items.at(m_at); }

    /// The next file, or the end
    void next()
    {
        if (m_at >= m_items.size()) {
            const QStringList paths = m_paths;
            const Done done = m_done;
            end();
            // not inside the reply: it may open a dialog
            QTimer::singleShot(0, qApp, [done, paths] { done(paths); });
            return;
        }
        QDir().mkpath(QFileInfo(item().path).absolutePath());
        m_file.setFileName(item().path);
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(item().path)));
            return;
        }
        m_next = 0;
        m_got = 0;
        pump();
    }

    void pump()
    {
        while (m_inFlight < kInFlight && m_next < item().size) {
            const qint64 offset = m_next;
            const qint64 length = std::min(kChunk, item().size - offset);
            m_next += length;
            ask(offset, length);
            if (m_ended)
                return;
        }
        if (m_inFlight == 0 && m_next >= item().size)
            finishItem();
    }

    void ask(qint64 offset, qint64 length)
    {
        if (!m_ipc || !m_ipc->isConnected()) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "The connection to the core was lost."));
            return;
        }
        ++m_inFlight;
        IpcMessage msg(IpcMsgType::ReadStream);
        msg.append(item().id);
        msg.append(offset);
        msg.append(length);
        m_ipc->sendRequest(std::move(msg), [self = QPointer(this), at = m_at, offset, length](const IpcMessage& r) {
            if (self && !self->m_ended && self->m_at == at)
                self->take(offset, length, r);
        });
    }

    void take(qint64 offset, qint64 length, const IpcMessage& r)
    {
        --m_inFlight;
        const QByteArray data = r.isValid() && r.fieldBool(0)
            ? r.fieldMap(1).value(QStringLiteral("data")).toByteArray() : QByteArray();
        if (data.isEmpty() || data.size() > length) {
            fail(r.isValid() ? QCoreApplication::translate("ArchivePreviewFile", "The core no longer has the file.")
                             : QCoreApplication::translate("ArchivePreviewFile", "The connection to the core was lost."));
            return;
        }
        if (!m_file.seek(offset) || m_file.write(data) != data.size()) {
            fail(QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(m_file.fileName())));
            return;
        }
        m_got += data.size();
        m_gotAll += data.size();
        if (m_total > 0)
            m_progress->setValue(int(m_gotAll * 1000 / m_total));   // may run events: canceled
        if (m_ended)
            return;
        if (data.size() < length)
            ask(offset + data.size(), length - data.size());
        if (!m_ended)
            pump();
    }

    void finishItem()
    {
        const bool ok = m_file.flush();
        m_file.close();
        const QString path = m_file.fileName();
        if (!ok) {
            m_file.remove();
            fail(QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(path)));
            return;
        }
        drop(m_items[m_at].id);
        m_paths << path;
        ++m_at;
        next();
    }

    void fail(const QString& why)
    {
        const QPointer<QWidget> window = m_window;
        end();
        AsyncMessageBox::warning(window, title(), why);
    }

    void end()
    {
        if (m_ended)
            return;
        m_ended = true;
        if (m_file.isOpen()) {   // cut short
            m_file.close();
            m_file.remove();
        }
        dropRest();
        if (m_progress) {
            m_progress->hide();
            m_progress->deleteLater();
        }
        deleteLater();
    }

    void dropRest()
    {
        for (qsizetype i = m_at; i < m_items.size(); ++i)
            drop(m_items[i].id);
    }

    void drop(QString& id)
    {
        if (id.isEmpty() || !m_ipc || !m_ipc->isConnected())
            return;
        IpcMessage msg(IpcMsgType::DropArchiveCopy);
        msg.append(id);
        m_ipc->sendRequest(std::move(msg));
        id.clear();
    }

    QPointer<IpcClient> m_ipc;
    QPointer<QWidget> m_window;
    QList<Item> m_items;
    QString m_label;
    Done m_done;
    qsizetype m_at = 0;
    qint64 m_total = 0;
    qint64 m_gotAll = 0;
    qint64 m_next = 0;
    qint64 m_got = 0;
    int m_inFlight = 0;
    QFile m_file;
    QStringList m_paths;
    QPointer<QProgressDialog> m_progress;
    bool m_ended = false;
};

void dropAll(IpcClient* ipc, const QList<Item>& items)
{
    for (const Item& item : items) {
        IpcMessage msg(IpcMsgType::DropArchiveCopy);
        msg.append(item.id);
        ipc->sendRequest(std::move(msg));
    }
}

/// Over kAskAbove: asked first. False: not wanted, or the link went (all dropped as it may).
[[nodiscard]] bool wanted(IpcClient* ipc, const QList<Item>& items, qint64 total, const QString& question, QWidget* parent)
{
    if (total <= kAskAbove)
        return true;
    const QPointer<IpcClient> guard = ipc;
    const QPointer<QWidget> window = parent;
    const bool yes = QMessageBox::question(parent, title(), question.arg(formatByteSize(quint64(total)))) == QMessageBox::Yes;
    if (!guard || !guard->isConnected())
        return false;
    if (!yes || !window) {
        dropAll(ipc, items);
        return false;
    }
    return true;
}

void fetch(IpcClient* ipc, const QCborMap& copy, QWidget* parent)
{
    const qint64 size = copy.value(QStringLiteral("size")).toInteger();
    const QString name = localName(copy.value(QStringLiteral("name")).toString());
    QList<Item> items{{copy.value(QStringLiteral("id")).toString(), size, {}}};
    if (items.first().id.isEmpty() || size <= 0 || name.isEmpty())
        return dropAll(ipc, items);
    if (!wanted(ipc, items, size, QCoreApplication::translate("ArchivePreviewFile", "The preview file has %1. Get it from the core?"), parent))
        return;
    const QString folder = makeFolder();
    if (folder.isEmpty()) {
        dropAll(ipc, items);
        QMessageBox::warning(parent, title(), QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(QDir::tempPath())));
        return;
    }
    items.first().path = QDir(folder).filePath(name);
    const QPointer<QWidget> window = parent;
    (new Transfer(ipc, items, QCoreApplication::translate("ArchivePreviewFile", "Getting the preview file from the core..."), parent,
                  [window](const QStringList& paths) {
                      if (paths.isEmpty())
                          return;
                      opener()(paths.first(), [window, path = paths.first()](bool opened) {
                          if (!opened)
                              QMessageBox::warning(window, title(), QCoreApplication::translate("ArchivePreviewFile", "No program is set up to open %1.")
                                                                        .arg(QDir::toNativeSeparators(path)));
                      });
                  }))->start();
}

/// The files are in @p folder: told, and shown
void extracted(const QString& folder, int count, int wantedCount, int leftOut, QWidget* parent)
{
    QString text = QCoreApplication::translate("ArchivePreviewFile", "%n file(s) extracted to %1.", nullptr, count)
                       .arg(QDir::toNativeSeparators(folder));
    if (count < wantedCount)
        text += u'\n' + QCoreApplication::translate("ArchivePreviewFile", "%n file(s) could not be extracted.", nullptr, wantedCount - count);
    if (leftOut > 0)
        text += u'\n' + QCoreApplication::translate("ArchivePreviewFile", "%n file(s) have not arrived whole yet and were left out.", nullptr, leftOut);
    if (count < wantedCount || leftOut > 0)
        QMessageBox::information(parent, title(), text);
    folderOpener()(folder);
}

void gotExtracted(IpcClient* ipc, const ExtractRequest& request, const QString& folder, bool remoteDisk, const IpcMessage& resp,
                  QWidget* parent);

void requestExtract(IpcClient* ipc, const ExtractRequest& request, const QString& folder, bool remoteDisk, QWidget* parent)
{
    IpcMessage msg(IpcMsgType::ExtractArchive);
    msg.append(request.kind);
    msg.append(request.id);
    msg.append(qint64(request.index));
    msg.append(remoteDisk);
    msg.append(QCborArray::fromStringList(request.entries));
    msg.append(remoteDisk ? QString() : folder);
    ipc->sendRequest(std::move(msg), [ipc, window = QPointer(parent), request, folder, remoteDisk](const IpcMessage& resp) {
        if (!window)
            return;
        if (!remoteDisk && resp.isValid() && resp.type() == IpcMsgType::Error && resp.fieldInt(0) == 412) {
            requestExtract(ipc, request, folder, true, window);   // a loopback core in a container
            return;
        }
        if (!IpcFeedback::checkOrWarn(resp, window, title())) {
            QDir().rmdir(folder);   // only while empty
            return;
        }
        // not inside the reply: it may ask
        QTimer::singleShot(0, window, [client = QPointer(ipc), window, request, folder, remoteDisk, resp] {
            if (client)
                gotExtracted(client, request, folder, remoteDisk, resp, window);
        });
    });
}

/// The core's answer to requestExtract()
void gotExtracted(IpcClient* ipc, const ExtractRequest& request, const QString& folder, bool remoteDisk, const IpcMessage& resp,
                  QWidget* parent)
{
    const QPointer<QWidget> window = parent;
    const QCborArray files = resp.fieldMap(1).value(QStringLiteral("files")).toArray();
    const int wantedCount = int(request.entries.size());
    if (!remoteDisk) {
        extracted(folder, int(files.size()), wantedCount, request.leftOut, window);
        return;
    }
    QList<Item> items;
    qint64 total = 0;
    for (const QCborValue& value : files) {
        const QCborMap file = value.toMap();
        Item item{file.value(QStringLiteral("id")).toString(), file.value(QStringLiteral("size")).toInteger(),
                  ArchiveReader::safeEntryPath(folder, file.value(QStringLiteral("path")).toString())};
        if (item.path.isEmpty() || item.size < 0) {   // not to be written here
            dropAll(ipc, {item});
            continue;
        }
        total += item.size;
        items << item;
    }
    if (items.isEmpty() || !wanted(ipc, items, total, QCoreApplication::translate("ArchivePreviewFile", "The extracted files have %1. Get them from the core?"), window))
        return;
    const int leftOut = request.leftOut;
    (new Transfer(ipc, items, QCoreApplication::translate("ArchivePreviewFile", "Getting the extracted files from the core..."), window,
                  [window, folder, wantedCount, leftOut](const QStringList& paths) {
                      if (window)
                          extracted(folder, int(paths.size()), wantedCount, leftOut, window);
                  }))->start();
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
            // not inside the reply: it may ask
            QTimer::singleShot(0, window, [client = QPointer(ipc), window, copy = resp.fieldMap(2)] {
                if (client)
                    fetch(client, copy, window);
            });
            return;
        }
        const QString path = resp.fieldString(1);
        findLocalFile(window, {path}, [client = QPointer(ipc), window, kind, id, index](const QString& found) {
            if (!found.isEmpty())
                opener()(found, {});
            else if (client)   // a loopback core in a container: not this disk
                createAndOpen(client, kind, id, index, true, window);
        });
    });
}

void extract(IpcClient* ipc, const ExtractRequest& request, bool remoteDisk, QWidget* parent)
{
    if (!ipc || !ipc->isConnected() || !parent || request.entries.isEmpty())
        return;
    static QString s_lastFolder;
    if (s_lastFolder.isEmpty())
        s_lastFolder = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    const QPointer<IpcClient> client(ipc);   // the folder dialog runs an event loop
    const QPointer<QWidget> window(parent);
    const QString chosen = folderPicker()(parent, s_lastFolder);
    if (chosen.isEmpty() || !client || !window)
        return;
    s_lastFolder = chosen;
    // a folder of its own, named as the archive: nothing there is overwritten
    const QDir dir(chosen);
    const QString base = folderName(request.archiveName);
    QString name = base;
    for (int n = 2; dir.exists(name); ++n)
        name = QStringLiteral("%1 (%2)").arg(base).arg(n);
    if (!dir.mkdir(name)) {
        QMessageBox::warning(parent, title(), QCoreApplication::translate("ArchivePreviewFile", "Cannot write %1").arg(QDir::toNativeSeparators(dir.filePath(name))));
        return;
    }
    requestExtract(client, request, dir.filePath(name), remoteDisk, window);
}

QString folderName(const QString& archiveName)
{
    QString name = QFileInfo(QString(archiveName).replace(u'\\', u'/')).completeBaseName();
    // x.part01.rar, x.7z.001, x.tar.gz: x
    static const QRegularExpression tail(QStringLiteral("\\.(part\\d+|7z|zip|rar|tar|\\d{3})$"), QRegularExpression::CaseInsensitiveOption);
    while (name.contains(tail))
        name.remove(tail);
    for (QChar& c : name)
        if (c < u' ' || QStringLiteral("<>:\"/\\|?*").contains(c))
            c = u'_';
    name = name.trimmed();
    while (name.endsWith(u'.'))
        name.chop(1);
    return name.isEmpty() ? QCoreApplication::translate("ArchivePreviewFile", "Extracted") : name;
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

std::function<void(const QString& path, std::function<void(bool opened)> done)>& opener()
{
    static std::function<void(const QString&, std::function<void(bool)>)> s_opener =
        [](const QString& path, std::function<void(bool)> done) { openLocalPath(path, nullptr, std::move(done)); };
    return s_opener;
}

std::function<void(const QString& folder)>& folderOpener()
{
    static std::function<void(const QString&)> s_opener = [](const QString& folder) { openLocalPath(folder); };
    return s_opener;
}

std::function<QString(QWidget* parent, const QString& start)>& folderPicker()
{
    static std::function<QString(QWidget*, const QString&)> s_picker = [](QWidget* parent, const QString& start) {
        return QFileDialog::getExistingDirectory(parent, QCoreApplication::translate("ArchivePreviewFile", "Extract to"), start);
    };
    return s_picker;
}

} // namespace eMule::ArchivePreviewFile
