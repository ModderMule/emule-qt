#include "pch.h"
/// @file CompletionRunner.cpp
/// @brief Runs the completion command — implementation.

#include "CompletionRunner.h"

#include "files/PartFile.h"
#include "prefs/DownloadCategory.h"
#include "prefs/Preferences.h"
#include "queue/UsenetQueue.h"
#include "UsenetSession.h"
#include "transfer/DownloadQueue.h"
#include "utils/OtherFunctions.h"

#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#endif
#ifdef EMULE_HAVE_ED3K
#include "Ed3kDownloads.h"
#include "Ed3kHosterJoin.h"
#endif

#include <QDateTime>
#include <QDir>
#include <QFileInfo>

namespace eMule {

namespace {

constexpr qint64 kSameDownloadMs = 10'000;

/// As the Category columns show it; empty for none.
QString categoryName(int index)
{
    if (index <= 0 || index >= thePrefs.categoryCount())
        return {};
    QStringList titles;
    for (const auto& cat : thePrefs.categories())
        titles << cat.title;
    return uniqueCategoryTitles(titles).value(index);
}

} // namespace

CompletionRunner::CompletionRunner(QObject* parent)
    : QObject(parent)
{
}

void CompletionRunner::watch(DownloadQueue* queue)
{
    if (!queue)
        return;
    connect(queue, &DownloadQueue::fileCompleted, this, [this](PartFile* file) {
        if (!file || file->isCandidate())
            return;
        CompletedDownload d;
        d.network = CompletedDownload::Ed2k;
        d.id = md4str(file->fileHash());
        d.name = file->fileName();
        d.category = categoryName(int(file->category()));
        d.setPaths({file->filePath()});
        d.size = qint64(uint64(file->fileSize()));
        completed(d);
    });
}

void CompletionRunner::watch(usenet::UsenetSession* session)
{
    if (!session)
        return;
    connect(session, &usenet::UsenetSession::itemFinished, this, [this, session](const QString& id, bool success) {
        const auto* item = success && session->queue() ? session->queue()->findItem(id) : nullptr;
        if (!item)
            return;
        CompletedDownload d;
        d.network = CompletedDownload::Usenet;
        d.id = id;
        d.name = item->name;
        d.category = categoryName(item->category);
        d.setPaths(item->publishedPaths);
        d.size = qint64(item->decodedBytes());
        completed(d);
    });
}

void CompletionRunner::watch([[maybe_unused]] bt::BtSession* session)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!session)
        return;
    connect(session, &bt::BtSession::downloadFinished, this, [this, session](const QString& id) {
        const auto t = session->torrent(id);
        if (!t)
            return;
        CompletedDownload d;
        d.network = CompletedDownload::Torrent;
        d.id = id;
        d.name = t->name;
        d.category = categoryName(t->category);
        d.savePath = QDir::toNativeSeparators(t->savePath);
        d.contentPath = QDir::toNativeSeparators(QDir(t->savePath).filePath(t->name));
        d.files = t->numFiles;
        if (t->numFiles > 1)
            d.rootPath = d.contentPath;
        d.size = t->size;
        d.origin = t->tracker;
        d.hashV1 = t->hashV1;
        d.hashV2 = t->hashV2;
        d.comment = t->comment;
        completed(d);
    });
#endif
}

void CompletionRunner::watch([[maybe_unused]] ed3k::Ed3kDownloads* downloads)
{
#ifdef EMULE_HAVE_ED3K
    if (!downloads)
        return;
    connect(downloads, &ed3k::Ed3kDownloads::completed, this, [this, downloads](const ::ed3k::Root& root, const QString& path) {
        const auto info = downloads->info(root);
        if (!info)
            return;
        CompletedDownload d;
        d.network = CompletedDownload::Ed3k;
        d.id = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(root.bytes.data()), qsizetype(root.bytes.size())).toHex());
        d.name = info->name;
        d.category = categoryName(info->category);
        d.setPaths({path});
        d.size = qint64(info->size);
        completed(d);
    });
#endif
}

void CompletionRunner::watch([[maybe_unused]] ed3k::Ed3kHosterJoin* hoster)
{
#ifdef EMULE_HAVE_ED3K
    if (!hoster)
        return;
    connect(hoster, &ed3k::Ed3kHosterJoin::downloadFinished, this, [this, hoster](quint32 id, const QStringList& files) {
        const auto item = hoster->item(id);
        if (!item)
            return;
        CompletedDownload d;
        d.network = CompletedDownload::Hoster;
        d.id = QStringLiteral("h%1").arg(id);
        d.name = item->name;
        d.category = categoryName(item->category);
        d.setPaths(files);
        for (const QString& f : files)
            d.size += QFileInfo(f).size();
        d.origin = item->host;
        completed(d);
    });
#endif
}

void CompletionRunner::completed(const CompletedDownload& d)
{
    if (!thePrefs.completionCommandEnabled() || !(thePrefs.completionCommandNetworks() & d.network))
        return;
    const QString command = thePrefs.completionCommand();
    if (command.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_started.removeIf([now](const auto& it) { return now - it.value() > kSameDownloadMs || now < it.value(); });
    const QString key = CompletionCommand::networkTag(d.network) + u'|' + d.id;
    if (m_started.contains(key))
        return;
    m_started.insert(key, now);
    if (starter)
        starter(command, d);
    else
        (void)CompletionCommand::start(command, d);
}

} // namespace eMule
