/// @file Ed3kDownloadsBridge.cpp
/// @brief Plain ed3k downloads over IPC — implementation.

#include "Ed3kDownloadsBridge.h"
#include "Ed3kOffGate.h"
#include "Ed3kBridge.h"
#include "Ed3kUploadsBridge.h"
#include "SingleTransfer.h"
#include "webserver/WebServer.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QFileInfo>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kDownloads.h"
#include "Ed3kEd2kJoin.h"
#include "Ed3kSearch.h"
#include "Ed3kSession.h"
#include "Ed3kSets.h"
#include "media/MediaInfo.h"
#include "prefs/Preferences.h"

#include "app/AppContext.h"
#include "files/KnownFile.h"
#include "files/SharedFileList.h"
#include "search/SearchList.h"
#include "transfer/UploadQueue.h"
#include "utils/DiskPool.h"
#include "utils/PathUtils.h"
#include "utils/BlockRuns.h"
#include "utils/Log.h"

#include <QDir>
#include <QFile>
#include <QObject>

#include <cstring>
#include <map>
#endif

namespace eMule::Ed3kDownloadsBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

#ifdef EMULE_HAVE_ED3K
ed3k::Ed3kDownloads* s_downloads = nullptr;
ed3k::Ed3kSearch* s_search = nullptr;
ed3k::Ed3kEd2kJoin* s_ed2kJoin = nullptr;
ed3k::Ed3kSets* s_sets = nullptr;
const QString kSetKey = QStringLiteral("set|");
#endif

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

QString noNode()
{
    return QCoreApplication::translate("eMule::Ed3kDownloadsBridge", "ed3k is not available.");
}

#ifdef EMULE_HAVE_ED3K
namespace ffi = ::ed3k;

/// Ed3kDownloads' block, and the piece of FileStatus.have (Protocol.md §12.5)
constexpr std::uint64_t kBarBlock = 256 * 1024;
constexpr std::uint64_t kBarPiece = 16 * kBarBlock;

QString hexOf(const ffi::Root& r)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(r.bytes.data()), qsizetype(r.bytes.size())).toHex());
}

std::optional<ffi::Root> rootOf(const QString& hex)
{
    const QByteArray raw = QByteArray::fromHex(hex.toLatin1());
    ffi::Root r;
    if (raw.size() != qsizetype(r.bytes.size()))
        return std::nullopt;
    std::memcpy(r.bytes.data(), raw.constData(), r.bytes.size());
    return r;
}

/// The missing ranges, eD2K's gap pairs (end inclusive)
QList<qint64> gapPairsOf(const ed3k::Ed3kDownloadInfo& info)
{
    QList<qint64> gaps;
    const auto& held = info.blocks;
    for (std::size_t b = 0; b < held.size();) {
        if (held[b]) {
            ++b;
            continue;
        }
        const std::size_t from = b;
        while (b < held.size() && !held[b])
            ++b;
        gaps << qint64(from * kBarBlock) << qint64(std::min<std::uint64_t>(b * kBarBlock, info.size) - 1);
    }
    return gaps;
}

/// Cancel as eD2K's CancelDownload (MFC MP_CANCEL): a complete file goes from disk too,
/// and from the eD2K share list (Ed3kShared follows it) once that worked
bool cancelDeleting(ed3k::Ed3kDownloads& d, const ffi::Root& root)
{
    const auto info = d.info(root);
    if (!info || info->state != ed3k::Ed3kDownloadInfo::State::Complete || info->path.isEmpty())
        return d.cancel(root);
    const QString path = QDir::cleanPath(info->path);
    if (theApp.uploadQueue)
        theApp.uploadQueue->releaseUploadFile(path);
    const bool done = d.cancel(root);   // closes the own share first
    if (!QFile::remove(path) && QFileInfo::exists(path)) {
        logWarning(QStringLiteral("Could not delete completed file: %1").arg(path));
        return done;
    }
    if (theApp.sharedFileList) {
        KnownFile* hit = nullptr;
        theApp.sharedFileList->forEachFile([&](KnownFile* f) {
            if (!hit && QDir::cleanPath(f->filePath()) == path)
                hit = f;
        });
        if (hit)
            theApp.sharedFileList->removeFile(hit);
    }
    return done;
}

QCborMap toCbor(const ed3k::Ed3kDownloadInfo& i)
{
    QCborMap m{
        {QStringLiteral("root"), hexOf(i.root)},
        {QStringLiteral("name"), i.name},
        {QStringLiteral("size"), qint64(i.size)},
        {QStringLiteral("done"), qint64(i.done)},
        {QStringLiteral("rate"), qint64(i.rate)},
        {QStringLiteral("transferred"), qint64(i.transferred)},
        {QStringLiteral("sources"), i.sources},
        {QStringLiteral("transferring"), i.transferring},
        {QStringLiteral("a4af"), i.a4af},
        {QStringLiteral("state"), int(i.state)},
        {QStringLiteral("priority"), i.priority},
        {QStringLiteral("category"), i.category},
        {QStringLiteral("owner"), i.owner},
        {QStringLiteral("path"), i.path},
        {QStringLiteral("addedOn"), i.addedOn},
        {QStringLiteral("completedOn"), i.completedOn},
        {QStringLiteral("error"), i.error},
        {QStringLiteral("missing"), i.missing},   // folder not available (disk unplugged)
        {QStringLiteral("previewPrio"), i.previewPrio},
        {QStringLiteral("isPreviewPossible"), i.previewPossible},
        {QStringLiteral("maxSources"), i.maxSources},
        // batch 15: "Node" / "Anonymous" (hops.md §1)
        {QStringLiteral("key"), s_downloads ? ed3k::Ed3kHide::keyName(s_downloads->keyOfRoot(i.root)) : QString()},
    };
    if (i.movePermille >= 0)
        m.insert(QStringLiteral("movePermille"), i.movePermille);
    if (i.completionPermille >= 0) {
        m.insert(QStringLiteral("completionPermille"), i.completionPermille);
        m.insert(QStringLiteral("copying"), i.copying);
    }
    // other names of the root known here (tooltip, Details); its row stays in Transfers only
    if (QCborArray aliases = Ed3kUploadsBridge::aliasesOf(QByteArray(reinterpret_cast<const char*>(i.root.bytes.data()),
                                                                      qsizetype(i.root.bytes.size())));
        !aliases.isEmpty())
        m.insert(QStringLiteral("aliases"), aliases);
    // HTTP sources not used while hiding (tooltip, Details); absent: none dropped
    if (i.waitingHashes && i.state == ed3k::Ed3kDownloadInfo::State::Downloading)
        m.insert(QStringLiteral("waitingHashes"), true);
    if (i.webDropped > 0)
        m.insert(QStringLiteral("webDropped"), i.webDropped);
    // the progress bar: held blocks as runs (BlockRuns.h), those asked for, sources per piece
    m.insert(QStringLiteral("blockSize"), qint64(kBarBlock));
    // HTTP whole read: its bytes on disk show as held, root checked at the end
    std::vector<bool> blocks = i.blocks;
    if (i.unchecked > 0) {
        std::uint64_t done = i.done;
        std::vector<bool> unverified(blocks.size(), false);
        const auto upTo = std::min(blocks.size(), std::size_t(i.unchecked / kBarBlock));
        for (std::size_t b = 0; b < upTo; ++b)
            if (!blocks[b]) {
                blocks[b] = true;
                unverified[b] = true;
                done += std::min(kBarBlock, i.size - std::uint64_t(b) * kBarBlock);
            }
        m.insert(QStringLiteral("done"), qint64(std::min(done, i.size)));
        // part detail (Display) draws them apart
        m.insert(QStringLiteral("unverified"), encodeBlockRuns(unverified));
    }
    m.insert(QStringLiteral("blocks"), encodeBlockRuns(blocks));
    if (!i.pending.empty())
        m.insert(QStringLiteral("pending"), encodeBlockRuns(i.pending));
    if (!i.availability.empty()) {
        m.insert(QStringLiteral("pieceSize"), qint64(kBarPiece));
        m.insert(QStringLiteral("avail"),
                 QByteArray(reinterpret_cast<const char*>(i.availability.data()), qsizetype(i.availability.size())));
    }
    // #320: its candidate files (Networks column)
    Ed3kBridge::appendCandidates(m, QByteArray(reinterpret_cast<const char*>(i.root.bytes.data()), qsizetype(i.root.bytes.size())));
    return m;
}

/// What the members in the list say about their set.
struct FolderSum {
    std::uint64_t missing = 0;     ///< bytes of unfinished ones
    std::uint64_t rate = 0;
    std::uint64_t transferred = 0;
    int sources = 0;
    int transferring = 0;
    int running = 0, paused = 0, failed = 0, verifying = 0;
    qint64 addedOn = 0;
    qint64 completedOn = 0;
    QString dir;                   ///< Folder::dir, "/" at the end
    QString gone;                  ///< a folder of a member not available (Ed3kDownloadInfo::missing)
};

void addTo(FolderSum& sum, const ed3k::Ed3kDownloadInfo& i)
{
    using S = ed3k::Ed3kDownloadInfo::State;
    if (i.state != S::Complete)
        sum.missing += i.size - std::min(i.size, i.done);
    sum.rate += i.rate;
    sum.transferred += i.transferred;
    sum.sources += i.sources;
    sum.transferring += i.transferring;
    sum.running += i.state == S::Downloading;
    sum.paused += i.state == S::Paused;
    sum.failed += i.state == S::Failed;
    sum.verifying += i.state == S::Verifying;
    sum.addedOn = sum.addedOn == 0 ? i.addedOn : std::min(sum.addedOn, i.addedOn);
    sum.completedOn = std::max(sum.completedOn, i.completedOn);
    if (sum.gone.isEmpty())
        sum.gone = i.missing;
}

QCborMap folderRow(std::uint32_t id, const ed3k::Ed3kSets::Folder& f, const FolderSum& sum)
{
    using S = ed3k::Ed3kDownloadInfo::State;
    const S state = sum.running > 0     ? S::Downloading
                    : sum.verifying > 0 ? S::Verifying
                    : sum.paused > 0    ? S::Paused
                    : sum.failed > 0    ? S::Failed
                                        : S::Complete;
    // taken before its list of files was found: no members yet
    const bool awaited = f.list != ed3k::Ed3kSets::ListState::Here;
    const S shown = !awaited ? state : f.startPaused ? S::Paused : S::Downloading;
    // files that left the list are here already
    const std::uint64_t done = f.size - std::min(f.size, sum.missing);
    return QCborMap{
        {QStringLiteral("root"), QString(kSetKey + QString::number(id))},
        {QStringLiteral("network"), QStringLiteral("set")},
        {QStringLiteral("name"), f.title},
        {QStringLiteral("size"), qint64(f.size)},
        {QStringLiteral("done"), qint64(done)},
        {QStringLiteral("files"), f.files},
        {QStringLiteral("rate"), qint64(sum.rate)},
        {QStringLiteral("transferred"), qint64(sum.transferred)},
        {QStringLiteral("sources"), sum.sources},
        {QStringLiteral("transferring"), sum.transferring},
        {QStringLiteral("state"), int(shown)},
        {QStringLiteral("listState"), int(f.list)},
        {QStringLiteral("priority"), f.priority},
        {QStringLiteral("category"), f.category},
        {QStringLiteral("path"), f.dir},
        {QStringLiteral("missing"), sum.gone},
        {QStringLiteral("addedOn"), awaited ? f.takenAt : sum.addedOn},
        {QStringLiteral("completedOn"), shown == S::Complete ? sum.completedOn : 0},
        {QStringLiteral("key"), ed3k::Ed3kHide::keyName(f.key)},
    };
}

/// The rows of the sets taken whose list of files is not here yet.
QCborArray awaitedRows()
{
    QCborArray rows;
    if (s_sets)
        for (const auto id : s_sets->awaited())
            if (const auto f = s_sets->folder(id))
                rows.append(folderRow(id, *f, {}));
    return rows;
}

/// An action on a set's row: all its members in the list; cancelled, the set goes too.
bool controlFolder(ed3k::Ed3kDownloads& d, std::uint32_t id, int action, int value)
{
    using S = ed3k::Ed3kDownloadInfo::State;
    if (!s_sets || !s_sets->folder(id))
        return false;
    if (s_sets->folder(id)->list != ed3k::Ed3kSets::ListState::Here) {
        // no members yet: the set alone
        switch (action) {
        case 0: return s_sets->setStartPaused(id, true);
        case 1: return s_sets->setStartPaused(id, false);
        case 2:
        case 7: return s_sets->unfollow(id);
        case 3: return s_sets->setPriority(id, value);
        case 4: return s_sets->setCategory(id, value);
        default: return false;
        }
    }
    const QString owner = ed3k::Ed3kSets::ownerOf(id);
    std::vector<std::pair<ffi::Root, S>> members;
    for (const auto& i : d.list())
        if (i.owner == owner)
            members.emplace_back(i.root, i.state);
    if (action == 3)
        s_sets->setPriority(id, value);
    if (action == 4)
        s_sets->setCategory(id, value);
    const bool unfinished = std::ranges::any_of(members, [](const auto& m) { return m.second != S::Complete; });
    // first: nothing of it is added again while the members go
    if ((action == 2 && unfinished) || action == 7)
        s_sets->unfollow(id);
    for (const auto& [root, state] : members) {
        switch (action) {
        case 0: (void)d.pause(root); break;
        case 1: (void)d.resume(root); break;
        case 2: (void)d.cancel(root); break;
        case 3: (void)d.setPriority(root, value); break;
        case 4: (void)d.setCategory(root, value); break;
        case 6: (void)d.setPreviewPrio(root, value != 0); break;
        // an unfinished set is cancelled: what is complete stays on disk
        case 7: (void)(unfinished && state == S::Complete ? d.cancel(root) : cancelDeleting(d, root)); break;
        default: return false;
        }
    }
    return true;
}

/// The eD2K hash of an ed3k search row of @p root (its hash = the root's head); empty: none.
QByteArray searchRowMd4(const ffi::Root& root)
{
    if (!theApp.searchList)
        return {};
    return theApp.searchList->ed3kEd2kOf(reinterpret_cast<const uint8*>(root.bytes.data()));
}

/// §14.4: a known eD2K hash makes it one eD2K download fed from ed3k too. true: answered.
bool addJoint(int seq, const ffi::Root& root, const QByteArray& md4, std::uint64_t size, const QString& name, int category,
              bool paused, const std::function<void(const IpcMessage&)>& reply)
{
    if (!s_ed2kJoin || md4.size() != 16)
        return false;
    const auto r = s_ed2kJoin->addDownload(root, md4, size, name, category, paused);
    if (r && !*r)
        return false;
    if (!r)
        reply(failure(seq, r.error()));
    else
        reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("root"), hexOf(root)},
                                                         {QStringLiteral("ed2k"), QString::fromLatin1(md4.toHex())}}));
    return true;
}

void answer(const IpcMessage& msg, ed3k::Ed3kDownloads& d, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    const auto ok = [&](const QCborValue& data = {}) { reply(IpcMessage::makeResult(seq, true, data)); };
    const auto bad = [&] {
        reply(failure(seq, QCoreApplication::translate("eMule::Ed3kDownloadsBridge", "Unknown ed3k download.")));
    };
    switch (msg.type()) {
    case IpcMsgType::GetEd3kDownloads:
        ok(listToCbor());
        break;
    case IpcMsgType::AddEd3kDownload: {
        const auto root = rootOf(msg.fieldString(0));
        if (!root) {
            bad();
            break;
        }
        ed3k::Ed3kDownloadSpec spec;
        spec.root = *root;
        spec.size = std::uint64_t(std::max<qint64>(0, msg.fieldInt(1)));
        spec.name = msg.fieldString(2);
        spec.category = int(msg.fieldInt(3));
        spec.paused = msg.fieldBool(4);
        if (spec.name.isEmpty())
            spec.name = hexOf(*root);
        // field 5: the row's eD2K hash (GUI); the web UI's rows are looked up here
        QByteArray md4 = QByteArray::fromHex(msg.fieldString(5).toLatin1());
        if (md4.size() != 16)
            md4 = searchRowMd4(*root);
        if (!d.contains(*root) && addJoint(seq, *root, md4, spec.size, spec.name, spec.category, spec.paused, reply))
            break;
        if (auto r = d.add(spec))
            ok(QCborMap{{QStringLiteral("root"), hexOf(*root)}});
        else
            reply(failure(seq, r.error()));
        break;
    }
    case IpcMsgType::AddEd3kDownloadLink: {
        // a link naming its eD2K hash and no HTTP source (ws=/wh= are ed3k's): one eD2K download
        const QByteArray utf8 = msg.fieldString(0).trimmed().toUtf8();
        if (auto p = ffi::parseFileLink(std::string_view(utf8.constData(), std::size_t(utf8.size())));
            p && p->ed2k && p->ws.empty() && p->wh.empty() && !d.contains(p->root)
            && std::ranges::none_of(p->other, [](const auto& kv) { return kv.first == "bt"; })) {
            const QByteArray md4(reinterpret_cast<const char*>(p->ed2k->data()), qsizetype(p->ed2k->size()));
            const QString name = p->name ? QString::fromUtf8(p->name->data(), qsizetype(p->name->size())) : hexOf(p->root);
            if (addJoint(seq, p->root, md4, p->size, name, int(msg.fieldInt(1)), msg.fieldBool(2), reply))
                break;
        }
        if (auto r = d.addLink(msg.fieldString(0), int(msg.fieldInt(1)), msg.fieldBool(2)))
            ok(QCborMap{{QStringLiteral("root"), hexOf(*r)}});
        else
            reply(failure(seq, r.error()));
        break;
    }
    case IpcMsgType::Ed3kDownloadControl: {
        const int action = int(msg.fieldInt(1));
        if (const QString key = msg.fieldString(0); key.startsWith(kSetKey)) {
            if (controlFolder(d, key.mid(kSetKey.size()).toUInt(), action, int(msg.fieldInt(2))))
                ok(true);
            else
                bad();
            break;
        }
        if (action == 5) {
            d.clearCompleted();
            ok();
            break;
        }
        const auto root = rootOf(msg.fieldString(0));
        bool done = false;
        // a set's member cancelled: left out, else its set would fetch it again
        if (root && s_sets && (action == 2 || action == 7))
            if (const auto i = d.info(*root); i && (action == 7 || i->state != ed3k::Ed3kDownloadInfo::State::Complete))
                if (const auto set = ed3k::Ed3kSets::idOfOwner(i->owner))
                    s_sets->leaveOut(set, *root);
        if (root) {
            switch (action) {
            case 0: done = d.pause(*root); break;
            case 1: done = d.resume(*root); break;
            case 2: done = d.cancel(*root); break;
            case 3: done = d.setPriority(*root, int(msg.fieldInt(2))); break;
            case 4: done = d.setCategory(*root, int(msg.fieldInt(2))); break;
            case 6: done = d.setPreviewPrio(*root, msg.fieldInt(2) != 0); break;   // preview parts first
            case 7: done = cancelDeleting(d, *root); break;   // Cancel/Delete: complete file off disk
            default: break;
            }
        }
        // pause of a paused one is no error worth a box: the list says what it is;
        // a done cancel has no row left to find
        if (root && (done || d.contains(*root)))
            ok(done);
        else
            bad();
        break;
    }
    default:
        reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown ed3k request")));
        break;
    }
}
#endif

/// Asked per row: its key, a stamp that differs once the row does, busy; true: it is built.
using WantsRow = std::function<bool(const QString& key, size_t stamp, bool busy)>;

/// Every row of the list (GetEd3kDownloads) that @p wants takes.
/// the node waits, or the temp dirs are still read (a sleeping disk): rows may be missing
bool starting()
{
#ifdef EMULE_HAVE_ED3K
    if (s_downloads && (s_downloads->isStarting() || (s_downloads->isStarted() && s_downloads->metsLoading())))
        return true;
#endif
    return Ed3kBridge::nodeStarting;
}

QCborArray rowsToCbor(const WantsRow& wants, [[maybe_unused]] bool& running, bool allNetworks = false)
{
    QCborArray list;
    // rows without a change counter (few): by what they show
    const auto appendWhole = [&](const QCborValue& row) {
        if (wants(row.toMap().value(QStringLiteral("root")).toString(), qHash(row), false))
            list.append(row);
    };
#ifdef EMULE_HAVE_ED3K
    if (s_downloads) {
        running = s_downloads->isStarted();
        std::map<std::uint32_t, FolderSum> folders;
        s_downloads->forEachRow([&](const ed3k::Ed3kDownloads::RowRef& r) {
            std::optional<ed3k::Ed3kDownloadInfo> info;
            if (r.busy)
                info = s_downloads->info(r.info.root);   // sources and the like, for the folder too
            FolderSum* folder = nullptr;
            const auto id = s_sets ? ed3k::Ed3kSets::idOfOwner(r.info.owner) : 0;
            if (id) {
                const auto [it, fresh] = folders.try_emplace(id);
                folder = &it->second;
                if (fresh)
                    if (const auto f = s_sets->folder(id))
                        folder->dir = f->dir + QLatin1Char('/');
                addTo(*folder, info ? *info : r.info);
            }
            const QByteArray root(reinterpret_cast<const char*>(r.info.root.bytes.data()), qsizetype(r.info.root.bytes.size()));
            const size_t stamp = qHashMulti(0, r.serial, int(s_downloads->keyOfRoot(r.info.root)), id,
                                            folder ? folder->dir : QString());
            if (!wants(hexOf(r.info.root), stamp, r.busy || Ed3kBridge::feedsDownload(root)))
                return;
            if (!info)
                info = s_downloads->info(r.info.root);
            if (!info)
                return;
            QCborMap row = toCbor(*info);
            if (folder) {
                row.insert(QStringLiteral("set"), QString(kSetKey + QString::number(id)));   // its folder's row
                const QString& at = info->targetPath.isEmpty() ? info->path : info->targetPath;
                if (folder->dir.size() > 1 && at.startsWith(folder->dir))
                    row.insert(QStringLiteral("setPath"), at.mid(folder->dir.size()));
            }
            list.append(row);
        });
        for (const auto& [id, sum] : folders)
            if (const auto f = s_sets->folder(id))
                appendWhole(folderRow(id, *f, sum));
        for (const auto& row : awaitedRows())
            if (!folders.contains(row.toMap().value(QStringLiteral("root")).toString().mid(kSetKey.size()).toUInt()))
                appendWhole(row);
    }
#endif
    QCborArray jobs;
    SingleTransfer::appendRows(jobs, allNetworks);
    for (const auto& row : std::as_const(jobs))
        appendWhole(row);
    return list;
}

} // namespace

void remapCategories([[maybe_unused]] const QHash<uint32, uint32>& oldToNew)
{
#ifdef EMULE_HAVE_ED3K
    if (s_downloads)
        s_downloads->remapCategories(oldToNew);
    if (s_sets)
        s_sets->remapCategories(oldToNew);
#endif
}

void setDownloads(ed3k::Ed3kDownloads* downloads)
{
#ifdef EMULE_HAVE_ED3K
    s_downloads = downloads;
#else
    (void)downloads;
#endif
}

void setSets([[maybe_unused]] ed3k::Ed3kSets* sets)
{
#ifdef EMULE_HAVE_ED3K
    s_sets = sets;
#endif
}

bool isDownloadsRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    return t >= 1140 && t <= 1149;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isDownloadsRequest(msg.type()))
        return false;
    // a torrent/usenet/hoster row: its own network acts, with ed3k off too
    if (msg.type() == IpcMsgType::Ed3kDownloadControl && SingleTransfer::isKey(msg.fieldString(0))) {
        if (SingleTransfer::control(msg.fieldString(0), int(msg.fieldInt(1)), msg.fieldInt(2)))
            reply(IpcMessage::makeResult(msg.seqId(), true, true));
        else
            reply(failure(msg.seqId(), QCoreApplication::translate("eMule::Ed3kDownloadsBridge", "This download's network does not do that.")));
        return true;
    }
    // ed3k off: nothing under config/ed3k is written
    if (Ed3kBridge::refuseWhileOff(msg, {IpcMsgType::GetEd3kDownloads}, reply))
        return true;
#ifdef EMULE_HAVE_ED3K
    if (s_downloads) {
        answer(msg, *s_downloads, reply);
        return true;
    }
#endif
    if (msg.type() == IpcMsgType::GetEd3kDownloads)
        reply(IpcMessage::makeResult(msg.seqId(), true, listToCbor()));
    else
        reply(failure(msg.seqId(), noNode()));
    return true;
}

bool downloadOf([[maybe_unused]] const QByteArray& root, bool& inProgress, QString& folder)
{
#ifdef EMULE_HAVE_ED3K
    ffi::Root r;
    if (!s_downloads || root.size() != qsizetype(r.bytes.size()))
        return false;
    std::memcpy(r.bytes.data(), root.constData(), r.bytes.size());
    const auto info = s_downloads->info(r);
    if (!info || info->state == ed3k::Ed3kDownloadInfo::State::Failed)
        return false;
    inProgress = info->state != ed3k::Ed3kDownloadInfo::State::Complete;
    folder = QFileInfo(info->path).absolutePath();
    return true;
#else
    (void)inProgress;
    (void)folder;
    return false;
#endif
}

bool wasCancelled([[maybe_unused]] const QByteArray& root)
{
#ifdef EMULE_HAVE_ED3K
    ffi::Root r;
    if (!s_downloads || root.size() != qsizetype(r.bytes.size()))
        return false;
    std::memcpy(r.bytes.data(), root.constData(), r.bytes.size());
    return s_downloads->wasCancelled(r);
#else
    return false;
#endif
}

bool fileOf([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] QString& path, [[maybe_unused]] QString& name)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r)
        return false;
    const auto info = s_downloads->info(*r);
    if (!info || info->state == ed3k::Ed3kDownloadInfo::State::Failed || info->path.isEmpty())
        return false;
    path = info->path;
    name = info->name;
    return true;
#else
    return false;
#endif
}

void setSearch([[maybe_unused]] ed3k::Ed3kSearch* search)
{
#ifdef EMULE_HAVE_ED3K
    s_search = search;
#endif
}

void setEd2kJoin([[maybe_unused]] ed3k::Ed3kEd2kJoin* join)
{
#ifdef EMULE_HAVE_ED3K
    s_ed2kJoin = join;
#endif
}

bool searchKad([[maybe_unused]] const QByteArray& root)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_search || root.size() != 32)
        return false;
    bool started = s_search->searchNotes(root);
    if (s_downloads) {
        ffi::Root r;
        std::copy_n(reinterpret_cast<const std::uint8_t*>(root.constData()), r.bytes.size(), r.bytes.begin());
        if (const auto info = s_downloads->info(r); info && !info->name.isEmpty())
            started = s_search->searchNames(root, info->name, info->size) || started;
    }
    return started;
#else
    return false;
#endif
}

namespace {

/// detailsOf() without what is read from the file; @p media: media info may be read from it
std::optional<QCborMap> memoryDetailsOf([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] bool generalOnly,
                                        [[maybe_unused]] bool& media)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r)
        return std::nullopt;
    const auto info = s_downloads->info(*r);
    if (!info)
        return std::nullopt;
    using State = ed3k::Ed3kDownloadInfo::State;
    // eD2K's tokens (CborSerializers statusToString, priorityToString)
    const auto status = [&] {
        switch (info->state) {
        case State::Paused:    return QStringLiteral("paused");
        case State::Verifying: return QStringLiteral("hashing");
        case State::Complete:  return QStringLiteral("complete");
        case State::Failed:    return QStringLiteral("error");
        default:               return QStringLiteral("ready");
        }
    }();
    static const char* const kPrio[] = {"low", "normal", "high", "veryHigh", "veryLow"};
    const QString prio = info->priority >= 0 && info->priority <= 4 ? QLatin1String(kPrio[info->priority])
                                                                    : QStringLiteral("normal");
    const qint64 done = qint64(std::min(info->done, info->size));
    QCborMap m{
        {QStringLiteral("network"), QStringLiteral("ed3k")},
        {QStringLiteral("hash"), hexOf(info->root)},
        {QStringLiteral("fileName"), info->name},
        {QStringLiteral("filePath"), info->path},
        {QStringLiteral("dataPath"), info->path},
        {QStringLiteral("fileSize"), qint64(info->size)},
        {QStringLiteral("completedSize"), done},
        {QStringLiteral("percentCompleted"), info->size > 0 ? 100.0 * double(done) / double(info->size) : 0.0},
        {QStringLiteral("downTransferred"), done},
        {QStringLiteral("status"), status},
        {QStringLiteral("downPriority"), prio},
        {QStringLiteral("datarate"), qint64(info->rate)},
        {QStringLiteral("sourceCount"), info->sources},
        {QStringLiteral("transferringSrcCount"), info->transferring},
        {QStringLiteral("a4afSrcCount"), info->a4af},
        {QStringLiteral("addedOn"), info->addedOn},
        {QStringLiteral("ed3kRoot"), hexOf(info->root)},
        {QStringLiteral("ed3kKey"), ed3k::Ed3kHide::keyName(s_downloads->keyOfRoot(info->root))},
    };
    if (QCborArray aliases = Ed3kUploadsBridge::aliasesOf(QByteArray(reinterpret_cast<const char*>(info->root.bytes.data()),
                                                                      qsizetype(info->root.bytes.size())));
        !aliases.isEmpty())
        m.insert(QStringLiteral("ed3kAliases"), aliases);
    if (QCborArray joins = Ed3kUploadsBridge::joinsOf(QByteArray(reinterpret_cast<const char*>(info->root.bytes.data()),
                                                                 qsizetype(info->root.bytes.size())));
        !joins.isEmpty())
        m.insert(QStringLiteral("ed3kJoins"), joins);
    // HTTP sources not used while hiding (hops.md §1); absent: none dropped
    if (info->waitingHashes && info->state == State::Downloading)
        m.insert(QStringLiteral("ed3kWaitingHashes"), true);
    if (info->webDropped > 0)
        m.insert(QStringLiteral("ed3kWebDropped"), info->webDropped);
    if (generalOnly)
        return m;
    // Comments: NOTE records found by "Search Kad" (Ed3kSearch::searchNotes)
    const QByteArray rootBytes(reinterpret_cast<const char*>(info->root.bytes.data()), qsizetype(info->root.bytes.size()));
    QCborArray comments;
    if (s_search)
        for (const auto& n : s_search->notesOf(rootBytes)) {
            if (n.text.isEmpty() && n.rating == 0)
                continue;
            const QString author = ed3k::Ed3kSearch::noteAuthor(n.nick, n.publisher);
            comments.append(QCborMap{{QStringLiteral("userName"), author.isEmpty() ? QStringLiteral("ed3k") : author},
                                     {QStringLiteral("origin"), QStringLiteral("ed3k")},
                                     {QStringLiteral("rating"), qint64(n.rating)},
                                     {QStringLiteral("comment"), n.text}});
        }
    m.insert(QStringLiteral("comments"), comments);
    m.insert(QStringLiteral("notesSearchRunning"), s_search && s_search->notesRunning(rootBytes));
    // File Names and Metadata: what KEYWORD records of this root carry (Ed3kSearch::searchNames)
    QCborArray names;
    QCborArray tags;
    if (s_search) {
        const auto found = s_search->namesOf(rootBytes);
        for (const auto& n : found)
            names.append(QCborMap{{QStringLiteral("name"), n.name}, {QStringLiteral("count"), qint64(n.publishers)}});
        // per tag the value of the most published name that has one; eD2K's tag types (2 string, 3 uint32)
        const auto text = [&tags, &found](const QString& tag, QString ed3k::Ed3kSearch::FoundName::*field) {
            for (const auto& n : found)
                if (!(n.*field).isEmpty()) {
                    tags.append(QCborMap{{QStringLiteral("name"), tag}, {QStringLiteral("type"), 2}, {QStringLiteral("strValue"), n.*field}});
                    return;
                }
        };
        const auto number = [&tags, &found](const QString& tag, std::uint32_t ed3k::Ed3kSearch::FoundName::*field) {
            for (const auto& n : found)
                if (n.*field != 0) {
                    tags.append(QCborMap{{QStringLiteral("name"), tag}, {QStringLiteral("type"), 3}, {QStringLiteral("intValue"), qint64(n.*field)}});
                    return;
                }
        };
        text(QStringLiteral("Artist"), &ed3k::Ed3kSearch::FoundName::artist);
        text(QStringLiteral("Album"), &ed3k::Ed3kSearch::FoundName::album);
        text(QStringLiteral("Title"), &ed3k::Ed3kSearch::FoundName::title);
        number(QStringLiteral("Length"), &ed3k::Ed3kSearch::FoundName::duration);
        number(QStringLiteral("Bitrate"), &ed3k::Ed3kSearch::FoundName::bitrate);
        text(QStringLiteral("Codec"), &ed3k::Ed3kSearch::FoundName::codec);
        text(QStringLiteral("Audio Languages"), &ed3k::Ed3kSearch::FoundName::audioLangs);
        text(QStringLiteral("Subtitles"), &ed3k::Ed3kSearch::FoundName::subLangs);
    }
    m.insert(QStringLiteral("sourceNames"), names);
    m.insert(QStringLiteral("tags"), tags);
    m.insert(QStringLiteral("namesSearchRunning"), s_search && s_search->namesRunning(rootBytes));
    m.insert(QStringLiteral("kadConnected"), theApp.ed3kConnected && theApp.ed3kConnected());
    // Media Info: read from the file once its head is here (eD2K reads it at completion)
    media = info->state == State::Complete || info->previewPossible;
    // ed3k Link tab
    ffi::FileLink link;
    link.root = info->root;
    link.size = info->size;
    if (!info->name.isEmpty())
        link.name = info->name.toStdString();
    if (const auto written = ffi::writeFileLink(link))
        m.insert(QStringLiteral("ed3kLink"), QString::fromStdString(*written));
    // Archive Preview: the missing ranges, eD2K's gap pairs (end inclusive)
    if (info->state != State::Complete) {
        QCborArray gaps;
        for (const qint64 v : gapPairsOf(*info))
            gaps.append(v);
        m.insert(QStringLiteral("archiveGaps"), gaps);
    }
    // verified blocks are on disk in place: the same preview copy as a torrent's
    m.insert(QStringLiteral("canRecoverArchive"), info->state != State::Complete && info->done > 0);
    return m;
#else
    return std::nullopt;
#endif
}

} // namespace

void detailsOf(const QString& hexRoot, bool generalOnly, QObject* guard,
               const std::function<void(const std::optional<QCborMap>&)>& reply)
{
    bool media = false;
    auto details = memoryDetailsOf(hexRoot, generalOnly, media);
    if (!details) {
        reply(std::nullopt);
        return;
    }
#ifdef EMULE_HAVE_ED3K
    // the file's size and media head: a slow or sleeping disk never stops the core
    diskPool().start([m = std::move(*details), media, reply, guard = QPointer(guard)]() mutable {
        const QString path = m.value(QStringLiteral("dataPath")).toString();
        m.insert(QStringLiteral("sizeOnDisk"), QFileInfo(path).size());
        MediaInfo mi;
        if (media && extractMediaInfo(path, mi))
            insertMediaInfoFields(m, mi);
        postToMainThread([m = std::optional(std::move(m)), reply, guard] {
            if (guard)
                reply(m);
        });
    });
#else
    (void)guard;
#endif
}

UsenetStreamSource streamFrom([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] qint64 offset,
                              [[maybe_unused]] bool steer)
{
    UsenetStreamSource src;
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r || offset < 0)
        return src;
    const auto info = s_downloads->info(*r);
    if (!info || info->state == ed3k::Ed3kDownloadInfo::State::Failed || info->path.isEmpty())
        return src;
    // had bytes (running or complete), file moved or deleted: 404, the GUI tells it
    if ((info->done > 0 || info->state == ed3k::Ed3kDownloadInfo::State::Complete)
        && !cachedFileExists(info->path))
        return src;
    const auto held = s_downloads->playFrom(*r, std::uint64_t(offset), steer);
    if (!held)
        return src;
    src.found = true;
    src.fileName = info->name;
    src.totalSize = qint64(info->size);
    src.availableEnd = qint64(*held);
    src.complete = info->state == ed3k::Ed3kDownloadInfo::State::Complete;
    src.progress = qint64(info->done);
    src.pieces = {{info->path, 0, 0, qint64(info->size)}};
    if (!src.complete && info->transferring == 0 && info->rate == 0)
        src.idleGaps = gapPairsOf(*info);
#endif
    return src;
}

std::optional<ArchiveSource> archiveSource([[maybe_unused]] const QString& hexRoot)
{
#ifdef EMULE_HAVE_ED3K
    using State = ed3k::Ed3kDownloadInfo::State;
    const auto r = rootOf(hexRoot);
    const auto info = s_downloads && r ? s_downloads->info(*r) : std::nullopt;
    if (!info || info->state == State::Failed || info->path.isEmpty())
        return std::nullopt;
    ArchiveSource s;
    s.name = info->name;
    s.size = qint64(info->size);
    s.complete = info->state == State::Complete;
    s.volumes = {ArchiveVolume{info->path, s.size, s.complete ? QList<qint64>() : gapPairsOf(*info)}};
    s.waiting = info->state == State::Downloading && thePrefs.downloadSeeking();
    s.canRecover = !s.complete && info->done > 0;
    return s;
#else
    return std::nullopt;
#endif
}

void fetchFirst([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] const ArchiveGaps& ranges)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r)
        return;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> list;
    for (const auto& [from, to] : ranges)
        list.emplace_back(std::uint64_t(from), std::uint64_t(to));
    (void)s_downloads->fetchFirst(*r, list);
#endif
}

QString moveTo([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] const QString& dir,
               [[maybe_unused]] const QString& partDir)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r)
        return QStringLiteral("no such download");
    return s_downloads->moveTo(*r, dir, partDir);
#else
    return QStringLiteral("no ed3k downloads");
#endif
}

QString rename([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] const QString& name)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r)
        return QStringLiteral("no such download");
    const auto done = s_downloads->rename(*r, name);
    return done ? QString() : done.error();
#else
    return QStringLiteral("no ed3k downloads");
#endif
}

bool addWebSource([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] const QString& url)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    return s_downloads && r && s_downloads->addWebSource(*r, url);
#else
    return false;
#endif
}

bool setSourceLimit([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] int limit)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    return s_downloads && r && s_downloads->setSourceLimit(*r, limit);
#else
    return false;
#endif
}

std::optional<int> swapA4af([[maybe_unused]] const QString& hexRoot)
{
#ifdef EMULE_HAVE_ED3K
    const auto r = rootOf(hexRoot);
    if (!s_downloads || !r)
        return std::nullopt;
    return s_downloads->swapA4af(*r);
#else
    return std::nullopt;
#endif
}

std::optional<QCborMap> webSourceRow([[maybe_unused]] const QByteArray& root, [[maybe_unused]] qint64 peerRate)
{
#ifdef EMULE_HAVE_ED3K
    ffi::Root r;
    if (!s_downloads || root.size() != qsizetype(r.bytes.size()))
        return std::nullopt;
    std::memcpy(r.bytes.data(), root.constData(), r.bytes.size());
    const auto web = s_downloads->webSourceOf(r);
    const auto info = s_downloads->info(r);
    if (!web || !info)
        return std::nullopt;
    // buildSourcePartMap's codes: 1 both have, 2 it has / we need, 4 receiving
    const int pieces = int((info->size + kBarPiece - 1) / kBarPiece);
    constexpr std::size_t kPer = std::size_t(kBarPiece / kBarBlock);
    QCborArray partMap;
    for (int p = 0; p < pieces; ++p) {
        const auto first = std::size_t(p) * kPer;
        bool ours = first < web->have.size();
        for (std::size_t b = first; ours && b < std::min(first + kPer, web->have.size()); ++b)
            ours = web->have[b];
        if (!ours && web->unchecked > 0)
            ours = std::min(info->size, std::uint64_t(p + 1) * kBarPiece) <= web->unchecked;
        const bool active = web->fetching && std::uint64_t(p) == web->at / kBarPiece;
        partMap.append(ours ? 1 : active ? 4 : 2);
    }
    const qint64 rate = web->fetching ? std::max<qint64>(0, qint64(info->rate) - peerRate) : 0;
    const QUrl url(web->url);
    return QCborMap{
        {QStringLiteral("network"), QStringLiteral("ed3k")},
        {QStringLiteral("isUrl"), true},
        {QStringLiteral("userName"), web->url},
        {QStringLiteral("userHash"), QString(QStringLiteral("ed3k:web:") + hexOf(r))},
        {QStringLiteral("software"), QStringLiteral("HTTP")},
        {QStringLiteral("softwareId"), -1},
        {QStringLiteral("downloadState"), web->fetching ? QStringLiteral("Downloading") : QStringLiteral("OnQueue")},
        {QStringLiteral("transferredDown"), qint64(web->unchecked)},
        {QStringLiteral("sessionDown"), qint64(web->unchecked)},
        {QStringLiteral("datarate"), rate},
        {QStringLiteral("availPartCount"), pieces},
        {QStringLiteral("partCount"), pieces},
        {QStringLiteral("addr"), url.host()},
        {QStringLiteral("port"), url.port(url.scheme() == QLatin1String("https") ? 443 : 80)},
        {QStringLiteral("noViewSharedFiles"), true},
        {QStringLiteral("sourceFrom"), -1},
        {QStringLiteral("sourcePartMap"), partMap},
    };
#else
    return std::nullopt;
#endif
}

std::optional<QCborMap> rowOf([[maybe_unused]] const QString& hexRoot)
{
#ifdef EMULE_HAVE_ED3K
    if (const auto root = rootOf(hexRoot); s_downloads && root)
        if (const auto info = s_downloads->info(*root))
            return toCbor(*info);
#endif
    return std::nullopt;
}

QCborMap listToCbor()
{
    bool running = false;
    const QCborArray rows = rowsToCbor([](const QString&, size_t, bool) { return true; }, running);
    return QCborMap{{QStringLiteral("running"), running}, {QStringLiteral("starting"), starting()},
                    {QStringLiteral("downloads"), rows}};
}

QCborMap changesToCbor(RowDelta<QString>& delta, uint64 since, qint64 nowMs, bool allNetworks)
{
    bool running = false;
    delta.begin(since, nowMs);
    const QCborArray rows = rowsToCbor(
        [&delta](const QString& key, size_t stamp, bool busy) { return delta.wants(key, stamp, busy); }, running,
        allNetworks);
    QCborMap reply = delta.end(rows);
    reply.insert(QStringLiteral("running"), running);
    reply.insert(QStringLiteral("starting"), starting());
    return reply;
}

qint64 statesStamp()
{
    size_t stamp = 0;
#ifdef EMULE_HAVE_ED3K
    if (s_downloads)
        s_downloads->forEachRow([&stamp](const ed3k::Ed3kDownloads::RowRef& r) {
            const auto& root = r.info.root.bytes;
            stamp = qHashMulti(stamp, QByteArrayView(reinterpret_cast<const char*>(root.data()), qsizetype(root.size())),
                               int(r.info.state));
        });
    for (const auto& row : awaitedRows())
        stamp = qHashMulti(stamp, row.toMap().value(QStringLiteral("root")).toString());
#endif
    return static_cast<qint64>(stamp);
}

QList<SingleTransfer::Job> progressJobs()
{
    QList<SingleTransfer::Job> out;
#ifdef EMULE_HAVE_ED3K
    if (!s_downloads)
        return out;
    using S = SingleTransfer::RowState;
    using D = ed3k::Ed3kDownloadInfo::State;
    for (const auto& i : s_downloads->list()) {
        SingleTransfer::Job j;
        j.size = qint64(i.size);
        j.done = qint64(i.done + i.unchecked);   // a whole HTTP read: on disk, checked at the end
        j.transferring = i.transferring;
        switch (i.state) {
        case D::Paused: j.state = S::Paused; break;
        case D::Verifying: j.state = S::Checking; break;
        case D::Complete: j.state = S::Complete; break;
        case D::Failed: j.state = S::Error; break;
        case D::Downloading: break;
        }
        out << j;
    }
#endif
    return out;
}

void connectPushes(ed3k::Ed3kDownloads& downloads, std::function<void(const IpcMessage&)> broadcast,
                   std::function<bool()> wanted)
{
#ifdef EMULE_HAVE_ED3K
    QObject::connect(&downloads, &ed3k::Ed3kDownloads::changed, &downloads, [broadcast, wanted] {
        if (wanted && !wanted())
            return;   // nobody listens
        broadcast(IpcMessage(IpcMsgType::PushEd3kDownloads, 0));
    });
#else
    (void)downloads;
    (void)broadcast;
    (void)wanted;
#endif
}

void connectSetPushes(ed3k::Ed3kSets& sets, std::function<void(const IpcMessage&)> broadcast, std::function<bool()> wanted)
{
#ifdef EMULE_HAVE_ED3K
    // only when an awaited row came, went or changed: members tell by Ed3kDownloads::changed
    QObject::connect(&sets, &ed3k::Ed3kSets::changed, &sets, [broadcast, wanted, last = awaitedRows()]() mutable {
        QCborArray rows = awaitedRows();
        if (rows == last)
            return;
        last = std::move(rows);
        if (wanted && !wanted())
            return;
        broadcast(IpcMessage(IpcMsgType::PushEd3kDownloads, 0));
    });
#else
    (void)sets;
    (void)broadcast;
    (void)wanted;
#endif
}

} // namespace eMule::Ed3kDownloadsBridge
