/// @file Ed3kBrowse.cpp
/// @brief Browsing shared files over ed3k, both ways — implementation.

#include "Ed3kBrowse.h"

#include "Ed3kFriends.h"
#include "Ed3kHide.h"
#include "Ed3kProto.h"
#include "Ed3kSearch.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"

#include "app/AppContext.h"
#include "files/SharedFileList.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"

#include <QCryptographicHash>
#include <QElapsedTimer>

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

constexpr qsizetype kNameMax = 255;        ///< browse.md §2, Protocol.md §10.7: bytes of UTF-8
constexpr qsizetype kFolderDepthMax = 32;  ///< file-set.md §2.1
/// a refresh takes at most about 1/50 of the main thread's time while a big share is scanned
constexpr qint64 kRefreshRest = 50;
constexpr qint64 kRefreshDelayMaxMs = 60'000;

QByteArray fileProto(const ffi::FileInfo& f)
{
    const auto text = [](const std::string& s) { return QByteArrayView(s.data(), qsizetype(s.size())); };
    const auto raw = [](const auto& a) { return QByteArrayView(reinterpret_cast<const char*>(a.data()), qsizetype(a.size())); };
    const QByteArray name = Ed3kShared::clipUtf8(QString::fromStdString(f.name), kNameMax).toUtf8();
    Ed3kProtoWriter w;
    w.bytes(1, raw(f.root.bytes)).varint(2, f.size).bytes(3, name);
    if (f.ed2k)
        w.bytes(4, raw(*f.ed2k));
    const auto number = [&w](std::uint32_t field, std::uint64_t v) {
        if (v != 0)
            w.varint(field, v);
    };
    const auto tag = [&w, &text](std::uint32_t field, const std::string& s) {
        if (!s.empty())
            w.bytes(field, text(s));
    };
    number(5, f.sources);
    number(6, f.duration);
    number(7, f.bitrate);
    number(8, f.setFiles);
    number(9, f.setSize);
    number(10, f.partial);
    tag(11, f.artist);
    tag(12, f.album);
    tag(13, f.title);
    tag(14, f.codec);
    tag(15, f.audioLangs);
    tag(16, f.subLangs);
    return w.data();
}

std::optional<ffi::FoundFile> readFile(QByteArrayView data)
{
    ffi::FoundFile f;
    bool root = false;
    Ed3kProtoReader r(data);
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        if (wire == 0) {
            std::uint64_t v = 0;
            if (!r.varint(v))
                return std::nullopt;
            switch (field) {
            case 2: f.size = v; break;
            case 5: f.sources = std::uint32_t(v); break;
            case 6: f.duration = std::uint32_t(v); break;
            case 7: f.bitrate = std::uint32_t(v); break;
            case 8: f.setFiles = std::uint32_t(v); break;
            case 9: f.setSize = v; break;
            case 10: f.partial = std::uint32_t(v); break;
            default: break;
            }
        } else if (wire == 2) {
            QByteArrayView b;
            if (!r.bytes(b))
                return std::nullopt;
            const auto text = [&b] { return std::string(b.data(), std::size_t(b.size())); };
            switch (field) {
            case 1:
                if (b.size() != qsizetype(f.root.bytes.size()))
                    return std::nullopt;
                std::memcpy(f.root.bytes.data(), b.data(), f.root.bytes.size());
                root = true;
                break;
            case 3: f.name = text(); break;
            case 4:
                if (b.size() == 16) {
                    f.ed2k.emplace();
                    std::memcpy(f.ed2k->data(), b.data(), 16);
                }
                break;
            case 11: f.artist = text(); break;
            case 12: f.album = text(); break;
            case 13: f.title = text(); break;
            case 14: f.codec = text(); break;
            case 15: f.audioLangs = text(); break;
            case 16: f.subLangs = text(); break;
            default: break;
            }
        } else if (!r.skip(wire)) {
            return std::nullopt;
        }
    }
    return root ? std::optional(std::move(f)) : std::nullopt;
}

} // namespace

Ed3kBrowse::Ed3kBrowse(Ed3kSession& session, Ed3kFriends& friends, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_friends(friends)
{
    m_pushTimer.setSingleShot(true);
    connect(&m_pushTimer, &QTimer::timeout, this, &Ed3kBrowse::refresh);
    // after Ed3kFriends took the event: a found friend's address is known then
    connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kBrowse::onEventPolled, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kBrowse::onSessionStatus);
    connect(&m_friends, &Ed3kFriends::friendsChanged, this, &Ed3kBrowse::onFriendsChanged);
    onSessionStatus();
}

Ed3kBrowse::~Ed3kBrowse() = default;

void Ed3kBrowse::setSources(Files files, FolderNames names)
{
    m_files = std::move(files);
    m_names = std::move(names);
    scheduleRefresh();
}

void Ed3kBrowse::setOptions(const Options& options)
{
    if (m_options == options)
        return;
    m_options = options;
    // at once: what may not be seen any more goes now
    applyAccess();
    refresh();
}

std::optional<Ed3kBrowse::Refusal> Ed3kBrowse::browse(const ffi::NodeId& node, const QString& title,
                                                      const std::optional<ffi::Address>& addr)
{
    if (!m_session.isRunning())
        return Refusal::NotRunning;
    const QString name = title.isEmpty() ? QString::fromLatin1(Ed3kFriends::toBytes(node.bytes).toHex().left(8)) : title;
    if (m_runs.contains(node)) {
        logStatusWarning(QStringLiteral("Requesting shared files from ed3k user %1 is already in progress").arg(name));
        return Refusal::Running;
    }
    // it goes out under the node key: a friend knows this node, a stranger would learn it
    if (m_session.hide().hidingWanted() && !m_friends.isFriend(node)) {
        logStatusWarning(QStringLiteral("Not requesting shared files from ed3k user %1: hiding is on, and only friends may learn this node").arg(name));
        return Refusal::Hiding;
    }
    Run run;
    run.title = name;
    run.addr = addr;
    run.folders.push_back({});
    const auto it = m_runs.emplace(node, std::move(run)).first;
    logStatusInfo(QStringLiteral("Requesting shared files from ed3k user %1").arg(name));
    if (!askNext(node, it->second)) {
        endRun(node, QStringLiteral("the request could not be sent"));
        return Refusal::Failed;
    }
    m_session.pump();
    return std::nullopt;
}

std::map<QString, QByteArray> Ed3kBrowse::viewOf(const std::vector<Item>& items, const QHash<QString, QString>& names)
{
    struct Folder {
        std::set<QString> folders;
        QByteArray files;
    };
    std::map<QString, Folder> view;
    view[QString()];   // an empty share still has its top level
    QHash<QString, QString> shownOf;   // local folder -> shown name
    for (const Item& item : items) {
        const QString local = item.path.left(std::max<qsizetype>(0, item.path.lastIndexOf(QLatin1Char('/'))));
        auto shown = shownOf.constFind(local);
        if (shown == shownOf.constEnd()) {
            QString name = cleanFolder(names.value(SharedFileList::pathKey(local)));
            if (name.isEmpty())
                name = kOtherFolder;
            shown = shownOf.insert(local, name);
            // every folder above it leads to it
            for (QString at = name; !at.isEmpty();) {
                const qsizetype slash = at.lastIndexOf(QLatin1Char('/'));
                const QString parent = slash < 0 ? QString() : at.left(slash);
                view[at];
                if (!view[parent].folders.insert(at.mid(slash + 1)).second)
                    break;
                at = parent;
            }
        }
        view[*shown].files += Ed3kProtoWriter().bytes(2, fileProto(item.info)).data();
    }
    std::map<QString, QByteArray> out;
    for (const auto& [name, folder] : view) {
        Ed3kProtoWriter w;
        for (const QString& f : folder.folders)
            w.bytes(1, f.toUtf8());
        out.emplace(name, w.data() + folder.files);
    }
    return out;
}

QString Ed3kBrowse::cleanFolder(const QString& name)
{
    QStringList out;
    for (QString part : name.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        for (QChar& c : part)
            if (c == QLatin1Char('\\') || c < QChar(0x20))
                c = QLatin1Char('_');
        if (part == QLatin1String(".") || part == QLatin1String(".."))
            part = QStringLiteral("_");
        out << Ed3kShared::clipUtf8(part, kNameMax);
        if (out.size() == kFolderDepthMax)
            break;
    }
    return out.join(QLatin1Char('/'));
}

std::optional<Ed3kBrowse::Listing> Ed3kBrowse::parse(QByteArrayView answer)
{
    Listing out;
    Ed3kProtoReader r(answer);
    while (!r.atEnd()) {
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        if (!r.tag(field, wire))
            return std::nullopt;
        if (wire != 2 || field > 2) {
            if (!r.skip(wire))
                return std::nullopt;
            continue;
        }
        QByteArrayView b;
        if (!r.bytes(b))
            return std::nullopt;
        if (field == 1)
            out.folders << QString::fromUtf8(b);
        else if (auto f = readFile(b))
            out.files.push_back(std::move(*f));
        else
            return std::nullopt;
    }
    return out;
}

void Ed3kBrowse::scheduleRefresh(bool hide)
{
    if (!m_attached || !anyoneAllowed())
        return;
    const int delay = hide ? m_minDelayMs : m_delayMs;
    if (!m_pushTimer.isActive() || m_pushTimer.remainingTime() > delay)
        m_pushTimer.start(delay);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kBrowse::onEventPolled(const ffi::Event& ev, bool* handled)
{
    namespace e = ffi::event;
    if (const auto* l = std::get_if<e::BrowseListing>(&ev)) {
        *handled = true;
        onListing(*l);
    } else if (const auto* f = std::get_if<e::BrowseFailed>(&ev)) {
        *handled = true;
        onFailed(*f);
    } else if (const auto* fo = std::get_if<e::FriendFound>(&ev)) {
        const auto it = m_runs.find(fo->node);
        if (it == m_runs.end() || !std::exchange(it->second.looking, false))
            return;
        it->second.addr = fo->addr;
        if (!askNext(fo->node, it->second))
            endRun(fo->node, QStringLiteral("the request could not be sent"));
    } else if (const auto* nf = std::get_if<e::FriendNotFound>(&ev)) {
        if (const auto it = m_runs.find(nf->node); it != m_runs.end() && it->second.looking)
            endRun(nf->node, QStringLiteral("not reachable"));
    }
}

void Ed3kBrowse::onSessionStatus()
{
    const bool running = m_session.isRunning();
    if (running == m_attached)
        return;
    m_attached = running;
    m_shown.clear();   // a new engine shows nothing
    if (running) {
        applyAccess();
        scheduleRefresh();
        return;
    }
    m_pushTimer.stop();
    m_allowed.clear();
    while (!m_runs.empty())
        endRun(ffi::NodeId(m_runs.begin()->first), QStringLiteral("the ed3k node stopped"));
}

void Ed3kBrowse::onFriendsChanged()
{
    // also emitted for an address or a name: the engine hears of a changed list only
    if (!m_attached || m_options.access != Access::Friends)
        return;
    const auto before = m_allowed;
    applyAccess();
    if (before == m_allowed)
        return;
    if (m_allowed.empty())
        clearShown();
    else
        scheduleRefresh();
}

void Ed3kBrowse::applyAccess()
{
    auto* e = m_session.engine();
    if (!e || !m_attached)
        return;
    std::set<ffi::NodeId> allowed;
    if (m_options.access == Access::Friends)
        for (const auto& f : m_friends.friends())
            allowed.insert(f.node);
    ffi::Result<> ok;
    switch (m_options.access) {
    case Access::Nobody: ok = e->browseSetAccess(m_session.now(), ffi::BrowseAccess::Nobody); break;
    case Access::Everybody: ok = e->browseSetAccess(m_session.now(), ffi::BrowseAccess::Everyone); break;
    case Access::Friends: {
        const std::vector<ffi::NodeId> nodes(allowed.begin(), allowed.end());
        ok = e->browseSetAccess(m_session.now(), ffi::BrowseAccess::Only, nodes);
        break;
    }
    }
    m_allowed = std::move(allowed);
    // Unsupported: the extension is off (ed3k.extOff)
    if (!ok && ok.error() != ffi::Error::Unsupported)
        logEd3kWarning(QStringLiteral("ed3k: who may browse the shared files was not set (error %1)").arg(int(ok.error())));
}

void Ed3kBrowse::refresh()
{
    m_pushTimer.stop();
    auto* e = m_session.engine();
    if (!e || !m_attached)
        return;
    if (!anyoneAllowed() || !m_files) {
        clearShown();
        return;
    }
    QElapsedTimer took;
    took.start();
    const auto view = viewOf(m_files(m_options.anonFiles), m_names ? m_names() : QHash<QString, QString>{});
    for (auto it = m_shown.begin(); it != m_shown.end();) {
        if (view.contains(it->first)) {
            ++it;
            continue;
        }
        const QByteArray name = it->first.toUtf8();
        (void)e->browseRemoveDir(std::string_view(name.constData(), std::size_t(name.size())));
        it = m_shown.erase(it);
    }
    for (const auto& [folder, content] : view) {
        const QByteArray digest = QCryptographicHash::hash(content, QCryptographicHash::Md5);
        if (const auto it = m_shown.find(folder); it != m_shown.end() && it->second == digest)
            continue;
        const QByteArray name = folder.toUtf8();
        const std::string_view dir(name.constData(), std::size_t(name.size()));
        if (auto ok = e->browseSetDir(dir, {reinterpret_cast<const std::byte*>(content.constData()), std::size_t(content.size())}); ok) {
            m_shown[folder] = digest;
        } else if (ok.error() == ffi::Error::Unsupported) {
            break;
        } else {
            // the old content may name a file that must not be seen any more
            (void)e->browseRemoveDir(dir);
            m_shown.erase(folder);
            logEd3kWarning(QStringLiteral("ed3k: a folder of the shared files cannot be browsed (error %1)").arg(int(ok.error())));
        }
    }
    m_delayMs = int(std::clamp<qint64>(took.elapsed() * kRefreshRest, m_minDelayMs, kRefreshDelayMaxMs));
}

void Ed3kBrowse::clearShown()
{
    m_pushTimer.stop();
    if (m_shown.empty())
        return;
    if (auto* e = m_session.engine())
        (void)e->browseClear();
    m_shown.clear();
}

bool Ed3kBrowse::anyoneAllowed() const
{
    return m_options.access == Access::Everybody || (m_options.access == Access::Friends && !m_allowed.empty());
}

bool Ed3kBrowse::askNext(const ffi::NodeId& node, Run& run)
{
    auto* e = m_session.engine();
    if (!e || run.folders.empty())
        return false;
    ffi::Source source = m_friends.sourceOf(node);
    if (!source.ep4 && !source.ep6 && run.addr)
        (run.addr->isV4() ? source.ep4 : source.ep6) = run.addr;
    const QByteArray folder = run.folders.front().toUtf8();
    return e->browse(m_session.now(), source, std::string_view(folder.constData(), std::size_t(folder.size()))).has_value();
}

void Ed3kBrowse::onListing(const ffi::event::BrowseListing& l)
{
    const auto it = m_runs.find(l.node);
    if (it == m_runs.end() || it->second.folders.empty())
        return;
    Run& run = it->second;
    const QString folder = run.folders.front();
    if (folder != QString::fromStdString(l.dir))
        return;
    auto* list = theApp.searchList;
    const auto listing = parse(QByteArrayView(reinterpret_cast<const char*>(l.listing.data()), qsizetype(l.listing.size())));
    if (!list || !listing) {
        endRun(l.node, QStringLiteral("unreadable answer"));
        return;
    }
    uint32& tab = m_tabs[l.node];
    if (run.answered && !list->hasSearch(tab)) {
        m_tabs.erase(l.node);
        m_runs.erase(it);   // the user closed the tab
        return;
    }
    const bool first = !std::exchange(run.answered, true);
    tab = list->openClientList(tab, run.title);
    const uint32 searchID = tab;
    run.partial = run.partial || !l.complete;
    run.lookedUp = false;
    for (ffi::FoundFile f : listing->files) {
        f.publisher = l.node;
        auto file = Ed3kSearch::toSearchFile(f);
        if (!file)
            continue;
        ++run.files;
        // browsed again: no second source of the same file
        if (const SearchFile* known = list->searchFileByHash(file->fileHash(), searchID); known && known->fileName() == file->fileName())
            continue;
        file->setDirectory(folder);
        file->addOrigins(SearchFile::OriginClient);
        file->setSearchID(searchID);
        if (m_judge)
            m_judge(*file, f);
        list->addToList(file.release(), true);
    }
    for (const QString& name : listing->folders) {
        const QString below = folder.isEmpty() ? name : folder + QLatin1Char('/') + name;
        if (run.seen >= kMaxFolders || below.count(QLatin1Char('/')) >= kFolderDepthMax) {
            run.partial = true;
            continue;
        }
        ++run.seen;
        run.folders.push_back(below);
    }
    const QString title = run.title;
    emit list->tabHeaderUpdated(searchID);
    emit listed(Ed3kFriends::toBytes(l.node.bytes), title, searchID, first);
    advance(l.node);
}

void Ed3kBrowse::onFailed(const ffi::event::BrowseFailed& f)
{
    const auto it = m_runs.find(f.node);
    if (it == m_runs.end() || it->second.folders.empty() || it->second.folders.front() != QString::fromStdString(f.dir))
        return;
    Run& run = it->second;
    const bool noRoute = f.failure.why == ffi::AskFailure::Unreachable || f.failure.why == ffi::AskFailure::Lost;
    if (noRoute && !run.lookedUp) {
        // a friend's address may be old: looked up once, then the same folder again
        const auto key = m_friends.keyOfNode(f.node);
        auto* e = m_session.engine();
        run.lookedUp = true;
        if (key && e && e->friendFind(m_session.now(), *key)) {
            run.looking = true;
            return;
        }
    }
    // a folder gone meanwhile: the rest is still listed
    constexpr std::uint32_t kNotFound = 3;   // Error.Code
    if (run.answered && f.failure.why == ffi::AskFailure::Refused && f.failure.code == kNotFound) {
        advance(f.node);
        return;
    }
    endRun(f.node, whyText(f.failure));
}

void Ed3kBrowse::advance(const ffi::NodeId& node)
{
    const auto it = m_runs.find(node);
    if (it == m_runs.end())
        return;
    it->second.folders.pop_front();
    if (it->second.folders.empty())
        endRun(node, {});
    else if (!askNext(node, it->second))
        endRun(node, QStringLiteral("the request could not be sent"));
}

void Ed3kBrowse::endRun(const ffi::NodeId& node, const QString& problem)
{
    const auto run = m_runs.extract(node);
    if (run.empty())
        return;
    const Run& r = run.mapped();
    if (!problem.isEmpty() && !r.answered)
        logStatusWarning(QStringLiteral("Cannot view shared files of ed3k user %1: %2").arg(r.title, problem));
    else if (!problem.isEmpty())
        logStatusWarning(QStringLiteral("The shared files of ed3k user %1 are incomplete (%2 files): %3").arg(r.title, argStr(r.files), problem));
    else if (r.files == 0)
        logStatusInfo(QStringLiteral("ed3k user %1 shares no files").arg(r.title));
    else
        logStatusInfo(QStringLiteral("%1 shared files of ed3k user %2%3").arg(argStr(r.files), r.title,
                                                                             r.partial ? QStringLiteral(" (more were not listed)") : QString()));
}

QString Ed3kBrowse::whyText(const ffi::AskFailed& f)
{
    constexpr std::uint32_t kUnsupported = 1;   // Error.Code
    constexpr std::uint32_t kDenied = 5;
    switch (f.why) {
    case ffi::AskFailure::NoCap: return QStringLiteral("not allowed");
    case ffi::AskFailure::Refused:
        return f.code == kUnsupported || f.code == kDenied ? QStringLiteral("not allowed")
                                                           : QStringLiteral("refused (%1)").arg(f.code);
    case ffi::AskFailure::Unreachable: return QStringLiteral("not reachable");
    case ffi::AskFailure::Lost: return QStringLiteral("connection lost");
    case ffi::AskFailure::Bad: return QStringLiteral("unreadable answer");
    }
    return {};
}

} // namespace eMule::ed3k
