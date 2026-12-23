#include "pch.h"
#include "utils/Ed2kLinkImporter.h"

#include "app/IpcClient.h"
#include "app/UiState.h"

#include "IpcMessage.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "utils/Clipboard.h"
#include "utils/HttpCacheLinkImporter.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/StatusBarNotifier.h"
#include "utils/TorrentLinks.h"
#include "utils/WebShareLink.h"
#include "utils/ScrollMessageBox.h"

#include <QApplication>
#include <QCborArray>
#include <QFileOpenEvent>
#include <QMessageBox>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QUrlQuery>

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

namespace eMule {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

/// One parsed file link, kept together with the line it came from. The raw line is what
/// gets sent to the daemon: it carries the hashset, AICH hash and source hints that a
/// rebuilt link would lose.
struct ParsedLink {
    QString rawLine;
    QString name;
    QString hashHex;  ///< uppercase, as produced by md4str — the daemon's own format
    uint64 size = 0;

    /// Why this one deserves a second look — "already downloaded", "previously
    /// cancelled". Empty for the ordinary case, and set only for links the user
    /// is being asked about rather than told about.
    QString note{};

    /// Ed3k (ed3k:file) and Magnet (BitTorrent): hashHex is the GetKnownTypes key, their
    /// handlers add them.
    enum class Kind : quint8 { Ed2k, Ed3k, Magnet };
    Kind kind = Kind::Ed2k;
};

/// Split link text into file links, collecting HTTP Cache configuration links into
/// @p configs and unparseable candidates into @p invalid.
Ed2kLinkImporter::OtherLinkHandler s_otherLinkHandler;
Ed2kLinkImporter::TorrentLinkHandler s_torrentLinkHandler;
Ed2kLinkImporter::TorrentFileHandler s_torrentFileHandler;
std::function<bool()> s_torrentsReady;
Ed2kLinkImporter::HosterLinkHandler s_hosterLinkHandler;
std::function<bool()> s_hosterReady;
std::function<void(QWidget*)> s_hosterSetupHandler;
Ed2kLinkImporter::HosterContainerHandler s_hosterContainerHandler;
Ed2kLinkImporter::Ed3kPassLinkHandler s_ed3kPassLinkHandler;
Ed2kLinkImporter::Ed3kLinkHandler s_ed3kLinkHandler;

/// The dn= of an ed3k link, decoded; empty without one.
QString ed3kLinkName(const QString& link)
{
    return ed3kLinkQuery(link).queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
}

/// Files @p link under its kind; false when it is none of the non-download kinds.
bool collectOther(const ED2KLink& link, Ed2kLinkImporter::OtherLinks& others)
{
    if (const auto* list = std::get_if<ED2KServerListLink>(&link))
        others.serverLists << list->address;
    else if (const auto* nodes = std::get_if<ED2KNodesListLink>(&link))
        others.nodesLists << nodes->address;
    else if (const auto* search = std::get_if<ED2KSearchLink>(&link))
        others.searches << search->searchTerm;
    else if (const auto* server = std::get_if<ED2KServerLink>(&link))
        others.servers.append(*server);
    else
        return false;
    return true;
}

/// A clipboard ed3k file link as a row of the shared known-file check and box.
ParsedLink fromEd3kLink(const QString& link)
{
    QString name = ed3kLinkName(link);
    if (name.isEmpty())
        name = redactLinkSecret(link);
    return {.rawLine = link, .name = name, .hashHex = Ed2kLinkImporter::ed3kKnownKey(link), .kind = ParsedLink::Kind::Ed3k};
}

/// The same for a clipboard BitTorrent magnet.
ParsedLink fromMagnet(const QString& link)
{
    return {.rawLine = link, .name = gui::magnetDisplayName(link), .hashHex = Ed2kLinkImporter::magnetKnownKey(link),
            .kind = ParsedLink::Kind::Magnet};
}

/// The raw links of one kind.
QStringList linksOf(const std::vector<ParsedLink>& links, ParsedLink::Kind kind)
{
    QStringList out;
    for (const ParsedLink& link : links) {
        if (link.kind == kind)
            out << link.rawLine;
    }
    return out;
}

std::vector<ParsedLink> parseLines(const QString& text, QStringList& invalid,
                                   std::vector<ED2KHttpCacheLink>& configs,
                                   Ed2kLinkImporter::OtherLinks& others, QStringList& torrents,
                                   QStringList& passLinks, QStringList& ed3kLinks,
                                   QList<QByteArray>& containers)
{
    std::vector<ParsedLink> links;

    for (const QString& candidate : Ed2kLinkImporter::splitLinks(text)) {
        // subscription.md §9.3: a credential, never in the invalid list (logged and shown)
        if (candidate.startsWith(QStringLiteral("ed3k:pass?"), Qt::CaseInsensitive)) {
            passLinks << candidate;
            continue;
        }
        // the other ed3k links (batch 15): to the link handler; may be credentials too
        if (candidate.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive)) {
            // a torrent set (bt=) goes with the magnets, so several are not asked one by one
            if (s_torrentLinkHandler && gui::isBitTorrentMagnet(candidate))
                torrents << candidate;
            else
                ed3kLinks << candidate;
            continue;
        }
        // a DLC shared as a web link (/open/#dlc:): to the Hoster tab
        if (QByteArray dlc = WebShareLink::dlcOf(candidate); !dlc.isEmpty()) {
            containers << std::move(dlc);
            continue;
        }
        // A BitTorrent magnet is not an eD2K link, but not an invalid line either
        if (gui::isBitTorrentMagnet(candidate)) {
            torrents << candidate;
            continue;
        }
        auto parsed = parseED2KLink(candidate);

        if (const auto* cfg = parsed ? std::get_if<ED2KHttpCacheLink>(&*parsed) : nullptr) {
            configs.push_back(*cfg);
            continue;
        }
        if (parsed && collectOther(*parsed, others))
            continue;

        const auto* fileLink = parsed ? std::get_if<ED2KFileLink>(&*parsed) : nullptr;
        if (!fileLink) {
            // Redacted: this list is logged and shown in a dialog, and a malformed
            // config link is the only kind that reaches it still carrying a secret.
            invalid << redactLinkSecret(candidate);
            continue;
        }

        links.push_back({candidate, fileLink->name, md4str(fileLink->hash.data()), fileLink->size});
    }
    return links;
}

/// Queue one download per eD2K link. Returns the number of requests sent.
int queueDownloads(const std::vector<ParsedLink>& links, IpcClient* ipc, int category)
{
    int sent = 0;
    if (!ipc)
        return sent;
    for (const ParsedLink& link : links) {
        if (link.kind != ParsedLink::Kind::Ed2k)
            continue;   // the other handlers'
        ipc->sendRequest(Ed2kLinkImporter::downloadRequest(link.hashHex, link.name, link.size,
                                                           link.rawLine, category));
        ++sent;
    }
    return sent;
}

/// Box title for @p links: their kind, or a general one for a mix.
[[nodiscard]] QString boxTitle(const std::vector<ParsedLink>& links)
{
    const auto kind = links.empty() ? ParsedLink::Kind::Ed2k : links.front().kind;
    if (!std::ranges::all_of(links, [kind](const ParsedLink& l) { return l.kind == kind; }))
        return QObject::tr("Download Links");
    switch (kind) {
    case ParsedLink::Kind::Ed3k:   return QObject::tr("ed3k link");
    case ParsedLink::Kind::Magnet: return QObject::tr("Magnet Link");
    case ParsedLink::Kind::Ed2k:   break;
    }
    return QObject::tr("eD2K Link");
}

/// One name per line, with its note in brackets when it has one.
[[nodiscard]] QStringList describe(const std::vector<ParsedLink>& links)
{
    QStringList names;
    names.reserve(static_cast<qsizetype>(links.size()));
    for (const ParsedLink& link : links) {
        names << (link.note.isEmpty()
                      ? link.name
                      : QStringLiteral("%1 (%2)").arg(link.name, link.note));
    }
    return names;
}

/// Confirm the download of @p links with the user. Always true for Prompt::Silent.
///
/// A link the core already has is listed with its note rather than hidden: the
/// box exists to let someone see what they are about to start, and "you already
/// have this" is the most useful thing it can say about a line.
bool confirmDownload(const std::vector<ParsedLink>& links, QWidget* parent,
                     Ed2kLinkImporter::Prompt prompt,
                     const std::function<void()>& beforePrompt)
{
    if (prompt == Ed2kLinkImporter::Prompt::Silent)
        return true;

    if (beforePrompt)
        beforePrompt();

    return ScrollMessageBox::question(
               parent, boxTitle(links),
               QObject::tr("Do you want to download the following file(s)?\n\n%1")
                   .arg(describe(links).join(QLatin1Char('\n'))),
               QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes;
}

/// Ask specifically about the links the core already has, for a caller that has
/// already confirmed the download itself.
///
/// Prompt::Silent means "the user has said yes to downloading these" — it does
/// not mean they have said yes to downloading them *again*, which is a different
/// question and the one this asks. Only the known links are dropped on a No: a
/// twenty-link paste must not lose nineteen good links to one it already has.
[[nodiscard]] bool confirmRedownload(const std::vector<ParsedLink>& known, QWidget* parent,
                                     const std::function<void()>& beforePrompt)
{
    if (beforePrompt)
        beforePrompt();

    return ScrollMessageBox::question(
               parent, boxTitle(known),
               QObject::tr("You have already downloaded the following file(s). "
                           "Download them again?\n\n%1")
                   .arg(describe(known).join(QLatin1Char('\n'))),
               QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes;
}

/// Known-file check, boxes and hand-over of @p links; the wanted ed3k ones go to @p takeEd3k.
void checkAndQueue(std::vector<ParsedLink> links, Ed2kLinkImporter::Result result, IpcClient* ipc, QWidget* parent,
                   Ed2kLinkImporter::Source source, Ed2kLinkImporter::Prompt prompt,
                   std::function<void(const Ed2kLinkImporter::Result&)> done, std::function<void()> beforePrompt,
                   int category, std::function<void(const QStringList&, QWidget*)> takeEd3k)
{
    if (links.empty() || !ipc || !ipc->isConnected()) {
        if (done)
            done(result);
        return;
    }

    // Ask the daemon which of these it already has. Only it can see the known-file and
    // cancelled lists; the GUI models cover downloading and currently-shared files alone.
    QCborArray hashes;
    for (const ParsedLink& link : links)
        hashes.append(link.hashHex);

    IpcMessage msg(IpcMsgType::GetKnownTypes);
    msg.append(hashes);

    const QPointer<QWidget> safeParent(parent);
    ipc->sendRequest(std::move(msg),
        [links = std::move(links), result, ipc = QPointer<IpcClient>(ipc), safeParent, source, prompt, category,
         done = std::move(done), beforePrompt = std::move(beforePrompt), takeEd3k = std::move(takeEd3k)]
        (const IpcMessage& resp) mutable
    {
        if (!ipc || !ipc->isConnected())
            return;

        // Everything below can open a modal box, and a box must never be opened
        // from inside the call stack that delivered this reply: it spins a nested
        // event loop, and a quit arriving during that loop unwinds every loop at
        // once — main() then destroys the IpcClient and its socket while the
        // socket-read notification is still below us, and Qt returns into freed
        // memory. One turn of the event loop puts the dialogs outside that stack.
        QCborArray types;
        if (resp.fieldBool(0))
            types = resp.fieldArray(1);
        const bool verdictOk = resp.fieldBool(0);

        QTimer::singleShot(0, qApp,
            [links = std::move(links), result, ipc, safeParent, source, prompt, types, verdictOk, category,
             done = std::move(done), beforePrompt = std::move(beforePrompt), takeEd3k = std::move(takeEd3k)]() mutable
    {
        if (!ipc || !ipc->isConnected())
            return;

        std::vector<ParsedLink> wanted;
        QString singleSkipMessage;
        const size_t linkCount = links.size();  // links is moved from below
        int knownCount = 0;                     // wanted entries carrying a note
        std::array<int, 3> skippedOf{};         // result.skipped by kind

        if (!verdictOk) {
            // No verdict from the daemon. An automatic import must not guess and prompt;
            // a manual one goes ahead unfiltered, and DownloadQueue::addDownloadFromED2KLink
            // still rejects anything already in the transfer list.
            logWarning(QStringLiteral("Ed2kLinkImporter: known-file lookup failed"));
            if (source == Ed2kLinkImporter::Source::Automatic) {
                if (done)
                    done(result);
                return;
            }
            wanted = std::move(links);
        } else {
            wanted.reserve(links.size());

            for (size_t i = 0; i < links.size(); ++i) {
                const auto type = i < static_cast<size_t>(types.size())
                    ? static_cast<SearchFile::KnownType>(types.at(static_cast<qsizetype>(i)).toInteger())
                    : SearchFile::KnownType::Unknown;

                if (!Ed2kLinkImporter::shouldSkip(type, source)) {
                    // Not skipped, but worth mentioning. The note follows the link
                    // into whichever box gets shown, so neither one has to work out
                    // a second time which links these were.
                    if (Ed2kLinkImporter::shouldConfirm(type, source)) {
                        links[i].note = Ed2kLinkImporter::skipReason(type);
                        ++knownCount;
                    }
                    wanted.push_back(std::move(links[i]));
                    continue;
                }

                ++result.skipped;
                ++skippedOf[static_cast<size_t>(links[i].kind)];
                result.skipDescriptions
                    << QStringLiteral("%1 — %2").arg(links[i].name, Ed2kLinkImporter::skipReason(type));
                singleSkipMessage = Ed2kLinkImporter::skipMessage(type, links[i].name);

                // A link the user pasted or clicked that goes nowhere deserves more than an
                // info line; the clipboard watcher is a background convenience and stays quiet.
                if (source == Ed2kLinkImporter::Source::Manual)
                    logError(singleSkipMessage);
                else
                    logInfo(singleSkipMessage);
            }
        }

        // A skipped link surfaces here whoever asked for the import — MFC posts these
        // unconditionally via LOG_STATUSBAR (CDownloadQueue::IsFileExisting,
        // srchybrid/DownloadQueue.cpp:326). One post per import, not one per skipped file,
        // and before the box below so the line is already painted behind it.
        if (result.skipped == 1)
            StatusBarNotifier::post(singleSkipMessage);
        else if (result.skipped > 1 && skippedOf[0] == result.skipped)
            StatusBarNotifier::post(Ed2kLinkImporter::tr("%n eD2K link(s) not added — already known",
                                       nullptr, result.skipped));
        else if (result.skipped > 1 && skippedOf[1] == result.skipped)
            StatusBarNotifier::post(Ed2kLinkImporter::tr("%n ed3k link(s) not added — already known",
                                       nullptr, result.skipped));
        else if (result.skipped > 1)
            StatusBarNotifier::post(Ed2kLinkImporter::tr("%n link(s) not added — already known",
                                       nullptr, result.skipped));

        // One link, and we are not adding it: saying nothing looks like the paste failed.
        // Several links stay log-only — the survivors are being queued, and a box per skip
        // would be noise.
        // Options › Files can turn it off: clicking each link twice in a browser made a box per link
        if (source == Ed2kLinkImporter::Source::Manual && result.skipped == 1 && linkCount == 1 && theUiState.knownLinkPopup()) {
            if (beforePrompt)
                beforePrompt();  // raise the main window; a browser click must not hide this
            QMessageBox::information(safeParent, boxTitle(links), singleSkipMessage);
        }

        if (wanted.empty()) {
            if (done)
                done(result);
            return;
        }

        // Prompt::Ask already lists everything, notes included, so one box covers
        // both questions. Prompt::Silent means the caller confirmed the download
        // and not the *re*-download, which is what this second box asks.
        if (prompt == Ed2kLinkImporter::Prompt::Silent && knownCount > 0) {
            std::vector<ParsedLink> known;
            known.reserve(static_cast<size_t>(knownCount));
            for (const ParsedLink& link : wanted) {
                if (!link.note.isEmpty())
                    known.push_back(link);
            }
            if (!confirmRedownload(known, safeParent, beforePrompt)) {
                std::erase_if(wanted, [](const ParsedLink& l) { return !l.note.isEmpty(); });
                result.skipped += knownCount;
                if (wanted.empty()) {
                    if (done)
                        done(result);
                    return;
                }
            }
        }

        if (!confirmDownload(wanted, safeParent, prompt, beforePrompt)) {
            if (done)
                done(result);
            return;
        }

        result.added = queueDownloads(wanted, ipc, category);   // a QPointer: null if gone while a box was open
        if (const QStringList files = linksOf(wanted, ParsedLink::Kind::Ed3k); !files.isEmpty()) {
            result.ed3kLinks = static_cast<int>(files.size());
            takeEd3k(files, safeParent);
        }
        if (const QStringList magnets = linksOf(wanted, ParsedLink::Kind::Magnet); !magnets.isEmpty() && s_torrentLinkHandler) {
            result.torrentLinks = static_cast<int>(magnets.size());
            s_torrentLinkHandler(magnets, safeParent);
        }
        if (done)
            done(result);
        });
    });
}

} // anonymous namespace

bool Ed2kLinkImporter::shouldSkip(SearchFile::KnownType type, Source source)
{
    switch (type) {
    // Re-adding these can never do anything useful, whoever asked for it.
    case SearchFile::KnownType::Shared:
    case SearchFile::KnownType::Downloading:
        return true;
    // The file is gone from the transfer list, so asking for it again is a legitimate
    // re-download request — honour it when the user typed or pasted the link themselves,
    // but never let the clipboard watcher start it unprompted.
    case SearchFile::KnownType::Downloaded:
    case SearchFile::KnownType::Cancelled:
        return source == Source::Automatic;
    case SearchFile::KnownType::NotDetermined:
    case SearchFile::KnownType::Unknown:
        break;
    }
    return false;
}

bool Ed2kLinkImporter::shouldConfirm(SearchFile::KnownType type, Source source)
{
    // The middle ground shouldSkip() has no room for. A manual paste of something
    // already downloaded is a legitimate request — but doing it silently is how
    // somebody re-fetches four gigabytes they already have without being told.
    // Automatic imports never reach here: shouldSkip() has already dropped these.
    switch (type) {
    case SearchFile::KnownType::Downloaded:
    case SearchFile::KnownType::Cancelled:
        return source == Source::Manual;
    case SearchFile::KnownType::Shared:
    case SearchFile::KnownType::Downloading:
    case SearchFile::KnownType::NotDetermined:
    case SearchFile::KnownType::Unknown:
        break;
    }
    return false;
}

QString Ed2kLinkImporter::skipReason(SearchFile::KnownType type)
{
    switch (type) {
    case SearchFile::KnownType::Shared:      return tr("already shared");
    case SearchFile::KnownType::Downloading: return tr("already downloading");
    case SearchFile::KnownType::Downloaded:  return tr("already known");
    case SearchFile::KnownType::Cancelled:   return tr("previously cancelled");
    default:                                 return {};
    }
}

QString Ed2kLinkImporter::skipMessage(SearchFile::KnownType type, const QString& name)
{
    switch (type) {
    // MFC makes no distinction between a shared file and one that is merely known: either
    // way we already have it (IDS_ERR_ALREADY_DOWNLOADED, srchybrid/DownloadQueue.cpp:332).
    case SearchFile::KnownType::Shared:
    case SearchFile::KnownType::Downloaded:
        return tr("You already have the file \"%1\".").arg(name);
    case SearchFile::KnownType::Downloading:
        return tr("You are already trying to download the file \"%1\".").arg(name);
    case SearchFile::KnownType::Cancelled:
        return tr("You previously cancelled the download of \"%1\".").arg(name);
    case SearchFile::KnownType::NotDetermined:
    case SearchFile::KnownType::Unknown:
        break;
    }
    return {};
}

QStringList Ed2kLinkImporter::splitLinks(const QString& text)
{
    const QString scheme = QStringLiteral("ed2k://");

    QStringList candidates;
    for (const QString& line : WebShareLink::unwrap(text).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        qsizetype start = line.indexOf(scheme, 0, Qt::CaseInsensitive);

        // Nothing that looks like an eD2K link: keep the line whole, so magnet links still
        // parse and anything else is reported as invalid instead of vanishing silently.
        if (start < 0) {
            const QString trimmed = line.trimmed();
            // ed3k links (no spaces, percent-encoded) inside other text: the links alone
            if (!trimmed.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive)
                && trimmed.contains(QStringLiteral("ed3k:"), Qt::CaseInsensitive)) {
                if (const QStringList ed3k = Clipboard::linksIn(trimmed, {QLatin1StringView("ed3k:")}); !ed3k.isEmpty()) {
                    candidates << ed3k;
                    continue;
                }
            }
            // magnets inside other text, or several on one line: the links alone
            if (!trimmed.contains(QStringLiteral("ed3k:"), Qt::CaseInsensitive)) {
                if (const QStringList magnets = gui::bitTorrentMagnetsIn(trimmed);
                    magnets.size() > 1
                    || (magnets.size() == 1 && !trimmed.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive))) {
                    candidates << magnets;
                    continue;
                }
            }
            if (!trimmed.isEmpty())
                candidates << trimmed;
            continue;
        }

        // A link ends where the next one begins — file names may contain spaces, so the
        // scheme is the only separator we can rely on within a line.
        while (start >= 0) {
            const qsizetype next = line.indexOf(scheme, start + scheme.size(), Qt::CaseInsensitive);
            const QString candidate =
                (next < 0 ? line.mid(start) : line.mid(start, next - start)).trimmed();
            if (!candidate.isEmpty())
                candidates << candidate;
            start = next;
        }
    }
    return candidates;
}

Ed2kLinkImporter::LinkKinds Ed2kLinkImporter::linkKindsIn(const QString& rawText)
{
    const QString text = normalizeEd2kLink(WebShareLink::unwrap(rawText));
    LinkKinds kinds;
    if (text.contains(QStringLiteral("ed2k://|file|"), Qt::CaseInsensitive))
        kinds |= LinkKind::File;
    if (text.contains(QStringLiteral("ed2k://|httpcache|"), Qt::CaseInsensitive))
        kinds |= LinkKind::HttpCache;
    // The trailing '|' is what keeps "ed2k://|serverlist|" out: it is a different link
    // type with a different handler, and offering to add it as a server adds nothing.
    if (text.contains(QStringLiteral("ed2k://|server|"), Qt::CaseInsensitive))
        kinds |= LinkKind::Server;
    for (const char* other : {"ed2k://|serverlist|", "ed2k://|nodeslist|", "ed2k://|search|"}) {
        if (text.contains(QLatin1String(other), Qt::CaseInsensitive))
            kinds |= LinkKind::Other;
    }
    if (text.contains(QStringLiteral("ed3k:"), Qt::CaseInsensitive))
        kinds |= LinkKind::Ed3k;
    return kinds;
}

bool Ed2kLinkImporter::isEd3kClipboardFileLink(const QString& link)
{
    return link.startsWith(QStringLiteral("ed3k:file?"), Qt::CaseInsensitive) && !gui::isBitTorrentMagnet(link);
}

QString Ed2kLinkImporter::ed3kKnownKey(const QString& link)
{
    const QUrlQuery query = ed3kLinkQuery(link);
    QString b3 = query.queryItemValue(QStringLiteral("b3"));
    while (b3.endsWith(u'='))
        b3.chop(1);   // padding allowed (spec 13.2)
    uint8 root[32]{};
    if (b3.size() != 52 || decodeBase32(b3, root, sizeof root) != sizeof root)
        return {};
    QString key = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(root), sizeof root).toHex());
    static const QRegularExpression md4(QStringLiteral("^[0-9a-fA-F]{32}$"));
    if (const QString e2 = query.queryItemValue(QStringLiteral("ed2k")); md4.match(e2).hasMatch())
        key += u':' + e2.toLower();
    return key;
}

QString Ed2kLinkImporter::magnetKnownKey(const QString& link)
{
    const auto flags = QRegularExpression::CaseInsensitiveOption;
    static const QRegularExpression v1(QStringLiteral("urn(?::|%3A)btih(?::|%3A)([0-9a-f]{40}|[a-z2-7]{32})(?![0-9a-z])"), flags);
    static const QRegularExpression v2(QStringLiteral("urn(?::|%3A)btmh(?::|%3A)1220([0-9a-f]{64})(?![0-9a-z])"), flags);
    // v1 first: it names a hybrid torrent (BtIds::idOf)
    if (const auto m = v1.match(link); m.hasMatch()) {
        const QString hash = m.captured(1);
        if (hash.size() == 40)
            return QStringLiteral("bt:v1:") + hash.toUpper();
        uint8 raw[20]{};
        if (decodeBase32(hash, raw, sizeof raw) != sizeof raw)
            return {};
        return QStringLiteral("bt:v1:")
            + QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(raw), sizeof raw).toHex().toUpper());
    }
    if (const auto m = v2.match(link); m.hasMatch())
        return QStringLiteral("bt:v2:") + m.captured(1).toUpper();
    return {};
}

bool Ed2kLinkImporter::hasClipboardMagnet(const QString& text)
{
    if (!text.contains(QStringLiteral("magnet:"), Qt::CaseInsensitive) && !text.contains(QStringLiteral("/open/#"), Qt::CaseInsensitive))
        return false;
    return std::ranges::any_of(splitLinks(text), [](const QString& l) {
        return l.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive) && gui::isBitTorrentMagnet(l);
    });
}

bool Ed2kLinkImporter::hasEd3kClipboardFileLink(const QString& text)
{
    // a web share link has its '?' encoded
    if (!text.contains(QStringLiteral("ed3k:file?"), Qt::CaseInsensitive) && !text.contains(QStringLiteral("/open/#"), Qt::CaseInsensitive))
        return false;
    return std::ranges::any_of(splitLinks(text), [](const QString& l) { return isEd3kClipboardFileLink(l); });
}

void Ed2kLinkImporter::setOtherLinkHandler(OtherLinkHandler handler)
{
    s_otherLinkHandler = std::move(handler);
}

void Ed2kLinkImporter::setTorrentLinkHandler(TorrentLinkHandler handler)
{
    s_torrentLinkHandler = std::move(handler);
}

bool Ed2kLinkImporter::sendTorrentLinks(const QStringList& magnets, QWidget* parent)
{
    if (!s_torrentLinkHandler || magnets.isEmpty())
        return false;
    s_torrentLinkHandler(magnets, parent);
    return true;
}

void Ed2kLinkImporter::setTorrentFileHandler(TorrentFileHandler handler)
{
    s_torrentFileHandler = std::move(handler);
}

void Ed2kLinkImporter::setTorrentsReady(std::function<bool()> ready)
{
    s_torrentsReady = std::move(ready);
}

bool Ed2kLinkImporter::torrentsReady()
{
    return s_torrentLinkHandler && s_torrentFileHandler && (!s_torrentsReady || s_torrentsReady());
}

void Ed2kLinkImporter::setEd3kPassLinkHandler(Ed3kPassLinkHandler handler)
{
    s_ed3kPassLinkHandler = std::move(handler);
}

void Ed2kLinkImporter::setEd3kLinkHandler(Ed3kLinkHandler handler)
{
    s_ed3kLinkHandler = std::move(handler);
}

void Ed2kLinkImporter::setHosterLinkHandler(HosterLinkHandler handler, std::function<bool()> ready)
{
    s_hosterLinkHandler = std::move(handler);
    s_hosterReady = std::move(ready);
}

bool Ed2kLinkImporter::hosterReady()
{
    return s_hosterLinkHandler && (!s_hosterReady || s_hosterReady());
}

bool Ed2kLinkImporter::hosterBuilt()
{
    return bool(s_hosterLinkHandler);
}

void Ed2kLinkImporter::setHosterSetupHandler(std::function<void(QWidget*)> handler)
{
    s_hosterSetupHandler = std::move(handler);
}

bool Ed2kLinkImporter::showHosterSetup(QWidget* parent)
{
    if (!s_hosterSetupHandler)
        return false;
    s_hosterSetupHandler(parent);
    return true;
}

bool Ed2kLinkImporter::sendHosterLinks(const QList<QStringList>& files, QWidget* parent,
                                       const QString& package)
{
    if (!hosterReady() || files.isEmpty())
        return false;
    s_hosterLinkHandler(files, package, parent);
    return true;
}

void Ed2kLinkImporter::setHosterContainerHandler(HosterContainerHandler handler)
{
    s_hosterContainerHandler = std::move(handler);
}

bool Ed2kLinkImporter::sendHosterContainer(const QString& name, const QByteArray& data, QWidget* parent)
{
    if (!s_hosterContainerHandler || !hosterReady() || data.isEmpty())
        return false;
    s_hosterContainerHandler(name, data, parent);
    return true;
}

bool Ed2kLinkImporter::sendTorrentFile(const QString& name, const QByteArray& data, QWidget* parent,
                                       const QList<int>& wantedFiles)
{
    if (!s_torrentFileHandler || data.isEmpty())
        return false;
    s_torrentFileHandler(name, data, wantedFiles, parent);
    return true;
}

Ed2kLinkImporter::OtherLinks Ed2kLinkImporter::otherLinksIn(const QString& text)
{
    OtherLinks others;
    for (const QString& candidate : splitLinks(text)) {
        if (const auto parsed = parseED2KLink(candidate))
            collectOther(*parsed, others);
    }
    return others;
}

QString Ed2kLinkImporter::linkFromFileOpenEvent(const QFileOpenEvent& event)
{
    // Both accessors, file() first — see the header for which one actually carries an
    // eD2K link and why. Whichever answers, the string is returned untouched: it has
    // been nowhere near a URL parser, and parseED2KLink() splits on '|' before decoding.
    for (const QString& candidate : {event.file(), event.url().toString()}) {
        if (candidate.startsWith(QStringLiteral("ed2k:"), Qt::CaseInsensitive)
            || candidate.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive)
            || candidate.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive)) {
            return candidate;
        }
    }
    return {};
}

Ipc::IpcMessage Ed2kLinkImporter::downloadRequest(const QString& hashHex, const QString& name,
                                                  quint64 size, const QString& rawLink, int category)
{
    IpcMessage msg(IpcMsgType::DownloadSearchFile);
    msg.append(hashHex);
    msg.append(name);
    msg.append(static_cast<qint64>(size));
    msg.append(rawLink);   // the daemon prefers the raw link (hashset, AICH, sources)
    msg.append(static_cast<qint64>(category));   // MFC CDirectDownloadDlg's category tabs
    return msg;
}

void Ed2kLinkImporter::importLinks(const QString& text, IpcClient* ipc, QWidget* parent,
                                   Source source, Prompt prompt,
                                   std::function<void(const Result&)> done,
                                   std::function<void()> beforePrompt, int category)
{
    Result result;
    std::vector<ED2KHttpCacheLink> configs;
    OtherLinks others;
    QStringList torrents;
    QStringList passLinks;
    QStringList ed3kLinks;
    QList<QByteArray> containers;
    std::vector<ParsedLink> links = parseLines(text, result.invalid, configs, others, torrents, passLinks, ed3kLinks,
                                               containers);

    // ed3k:pass links: manual only (a voucher on the clipboard may be meant for someone else)
    if (!passLinks.isEmpty() && source == Source::Manual && s_ed3kPassLinkHandler) {
        result.ed3kPassLinks = static_cast<int>(passLinks.size());
        if (beforePrompt)
            beforePrompt();
        s_ed3kPassLinkHandler(passLinks, parent);
    }

    // the other ed3k links (batch 15): file links in one call, the rest each on its own; no
    // handler: invalid. Clipboard watcher: plain file links only (as eD2K file links)
    if (source == Source::Automatic)
        ed3kLinks.removeIf([](const QString& l) { return !isEd3kClipboardFileLink(l); });
    if (!ed3kLinks.isEmpty()) {
        if (s_ed3kLinkHandler && source == Source::Automatic) {
            // one known-file check and one box with the eD2K links, below
            ed3kLinks.removeDuplicates();
            for (const QString& l : std::as_const(ed3kLinks))
                links.push_back(fromEd3kLink(l));
        } else if (s_ed3kLinkHandler) {
            result.ed3kLinks = static_cast<int>(ed3kLinks.size());
            if (beforePrompt)
                beforePrompt();
            QStringList files;
            for (const QString& l : std::as_const(ed3kLinks)) {
                if (!isEd3kClipboardFileLink(l))
                    s_ed3kLinkHandler({l}, parent, source);
                else if (!files.contains(l))
                    files << l;
            }
            if (!files.isEmpty())
                s_ed3kLinkHandler(files, parent, source);
        } else if (source == Source::Manual) {
            for (const QString& l : ed3kLinks)
                result.invalid << redactLinkSecret(l);
        }
    }

    // Clipboard watcher: magnets join the same check and box; not while BitTorrent is off.
    // Torrent sets (ed3k: bt=) stay manual
    if (source == Source::Automatic && s_torrentLinkHandler && thePrefs.btEnabled()) {
        torrents.removeDuplicates();
        for (const QString& m : std::as_const(torrents)) {
            if (m.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive))
                links.push_back(fromMagnet(m));
        }
    }

    // BitTorrent magnets in a manual paste: to the Torrents tab.
    // No handler = built without BitTorrent: say so rather than drop them.
    if (!torrents.isEmpty() && source == Source::Manual) {
        if (s_torrentLinkHandler) {
            result.torrentLinks = static_cast<int>(torrents.size());
            if (beforePrompt)
                beforePrompt();
            s_torrentLinkHandler(torrents, parent);
        } else {
            result.invalid << torrents;
        }
    }

    // Web-shared DLC containers: to the Hoster tab, manual only. Hosters off or not built: invalid
    if (!containers.isEmpty() && source == Source::Manual) {
        if (beforePrompt && hosterReady())
            beforePrompt();
        for (const QByteArray& dlc : std::as_const(containers)) {
            if (sendHosterContainer(QStringLiteral("links.dlc"), dlc, parent))
                ++result.hosterContainers;
            else
                result.invalid << QString(kWebsiteUrl) + WebShareLink::kOpenPath + WebShareLink::kDlcPrefix + u'\u2026';
        }
    }

    // Lists, searches and servers: only when a person asked (MFC acts on every such
    // link it is handed; the clipboard watcher here hands over file links only).
    if (others.count() > 0 && source == Source::Manual && s_otherLinkHandler) {
        result.otherLinks = others.count();
        if (beforePrompt)
            beforePrompt();
        s_otherLinkHandler(others, parent);
    }

    // Configuration links take their own route: they start no download, and they
    // always confirm with the user no matter what @p prompt says — pasting a batch
    // of links is consent to download them, not to store somebody's credential.
    if (!configs.empty()) {
        result.httpCacheConfigs = static_cast<int>(configs.size());
        HttpCacheLinkImporter::apply(configs.front(), ipc, parent, {}, beforePrompt);

        // One at a time: chaining dialogs behind each other is worse than saying so.
        if (configs.size() > 1) {
            logWarning(tr("%n further HTTP Cache link(s) ignored — apply one at a time.",
                          nullptr, static_cast<int>(configs.size()) - 1));
        }
    }

    checkAndQueue(std::move(links), std::move(result), ipc, parent, source, prompt, std::move(done),
                  std::move(beforePrompt), category,
                  [source](const QStringList& files, QWidget* p) {
                      if (s_ed3kLinkHandler)
                          s_ed3kLinkHandler(files, p, source);
                  });
}

void Ed2kLinkImporter::checkEd3kFileLinks(const QStringList& files, IpcClient* ipc, QWidget* parent, Prompt prompt,
                                          std::function<void(const QStringList&)> confirmed,
                                          std::function<void()> beforePrompt)
{
    std::vector<ParsedLink> links;
    for (const QString& l : files)
        links.push_back(fromEd3kLink(l));
    checkAndQueue(std::move(links), {}, ipc, parent, Source::Manual, prompt, {}, std::move(beforePrompt), 0,
                  [confirmed = std::move(confirmed)](const QStringList& wanted, QWidget*) { confirmed(wanted); });
}

} // namespace eMule
