#include "pch.h"
#include <QFileInfo>
#ifdef EMULE_HAVE_BITTORRENT
#include "panels/TorrentPanel.h"
#endif
#ifdef EMULE_HAVE_HOSTER_JD
#include "panels/HosterPanel.h"
#endif
#include "panels/UsenetPanel.h"
#include "panels/IrcPanel.h"
#include "app/ExternalLinkHandler.h"

#include "app/AppConfig.h"
#include "app/Ed3kLinkActions.h"
#include "app/Ed3kLiveWatch.h"
#include "app/Ed3kNameOpener.h"
#include "dialogs/AddEd3kFolderDialog.h"
#include "dialogs/CollectionViewDialog.h"
#include "dialogs/Ed3kJoinFilesDialog.h"
#include "dialogs/Ed3kSetsDialog.h"
#include "app/IpcClient.h"
#include "app/MainWindow.h"
#include "app/UiState.h"
#include "panels/MessagesPanel.h"
#include "panels/SearchPanel.h"
#include "protocol/ED2KLink.h"
#include "files/Collection.h"
#include "prefs/Preferences.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/Log.h"
#include "utils/StatusBarNotifier.h"
#include "utils/ContainerDrop.h"
#include "utils/Ed3kFolderFile.h"
#include "utils/TorrentLinks.h"
#include "utils/ModalHost.h"
#include "utils/PlainMessageBox.h"
#include "utils/ScrollMessageBox.h"
#include "utils/ArgStr.h"
#include "utils/AsyncMessageBox.h"
#include "utils/StringUtils.h"

#include <QDesktopServices>
#include <QEvent>
#include <QFileOpenEvent>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>
#include <QPushButton>
#include <QUrl>
#include <QUrlQuery>

#include <memory>
#include <utility>

namespace eMule {

namespace {

/// The query of an ed3k link (after '?')
QUrlQuery ed3kQuery(const QString& link)
{
    return ed3kLinkQuery(link);
}

using Ed3kLinkActions::errorText;
using Ed3kLinkActions::replyError;

} // namespace

ExternalLinkHandler::ExternalLinkHandler(QObject* parent)
    : QObject(parent)
{
}

void ExternalLinkHandler::setMainWindow(MainWindow* mainWindow)
{
    m_mainWindow = mainWindow;
    if (m_names)
        m_names->setDialogParent(mainWindow);
    flushPending();
}

void ExternalLinkHandler::setIpcClient(IpcClient* ipc)
{
    m_ipc = ipc;
    if (ipc) {
        // Also fires on every later reconnect, which costs nothing: with the queue empty
        // flushPending() returns immediately.
        // Queued: these may ask, and a dialog inside the push would stop all IPC
        constexpr auto queued = Qt::ConnectionType(Qt::QueuedConnection | Qt::UniqueConnection);
        connect(ipc, &IpcClient::connected, this, &ExternalLinkHandler::flushPending, queued);
        connect(ipc, &IpcClient::ed3kBootstrapAsk, this, &ExternalLinkHandler::askBootstrapSource, queued);
        // ed3k sets: a website that is none (name.md §6.1), a new version to take (file-set.md §5.3)
        // member slot: UniqueConnection asserts on a lambda
        connect(ipc, &IpcClient::ed3kSetOffered, this, &ExternalLinkHandler::onEd3kSetOffered, queued);
        connect(ipc, &IpcClient::ed3kJoinFilesAsked, this, &ExternalLinkHandler::askEd3kJoinFiles, Qt::UniqueConnection);
        connect(ipc, &IpcClient::ed3kSetVersion, this, &ExternalLinkHandler::tellEd3kSetVersion, Qt::UniqueConnection);
        // subscription.md §5.1: a bought pass of several scopes waits for the user's word
        connect(ipc, &IpcClient::ed3kPaidScopesWarn, this, &ExternalLinkHandler::askEd3kPassScopes, queued);
        // name.md §6.6: a page posted to a website: the user says yes before anything is signed
        connect(ipc, &IpcClient::ed3kSitePost, this, &ExternalLinkHandler::askEd3kSitePost, Qt::UniqueConnection);
        // §9.3: ed3k:pass links pasted by hand (Paste Links, Transfers) come here too
        Ed2kLinkImporter::setEd3kPassLinkHandler([self = QPointer(this)](const QStringList& links, QWidget* parent) {
            if (!self)
                return;
            for (const QString& l : links)
                Ed3kSetsDialog::addPassLink(parent ? parent : self->m_mainWindow.data(), self->m_ipc, l);
        });
        // batch 15: the other ed3k links pasted by hand (friend, node, cache, set, …) come here;
        // the clipboard watcher's file links too, asked by the importer with its eD2K file links
        Ed2kLinkImporter::setEd3kLinkHandler([self = QPointer(this)](const QStringList& links, QWidget*,
                                                                    Ed2kLinkImporter::Source source) {
            if (!self)
                return;
            if (source == Ed2kLinkImporter::Source::Automatic) {
                if (thePrefs.ed3kEnabled())
                    self->addEd3kFileLinks(links, true);
            } else if (links.size() > 1 && self->canOpenNow()) {
                self->addEd3kFileLinks(links, false);   // only file links come together
            } else {
                for (const QString& link : links)
                    self->open(link);
            }
        });
        // ed3k:name links and names typed in the browser (name.md); its links come back here
        if (!m_names) {
            m_names = new Ed3kNameOpener(ipc, [this](const QString& link) { open(link); }, this);
            m_names->setDialogParent(m_mainWindow);
        }
    }
    flushPending();
}

void ExternalLinkHandler::open(const QString& link, bool askKnown)
{
    if (link.isEmpty())
        return;

    // Only an import needs the daemon. The version-check sentinel and plain web links go
    // to the browser and must not wait behind a connection that may never come up.
    const bool needsDaemon = link.startsWith(QStringLiteral("ed2k:"), Qt::CaseInsensitive)
                             || link.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive)
                             || link.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive);
    if (needsDaemon && !canOpenNow()) {
        queueForLater({link, false, askKnown});
        return;
    }

    openNow(link, askKnown);
}

void ExternalLinkHandler::openFile(const QString& path, bool askKnown)
{
    if (path.isEmpty())
        return;

    // No needsDaemon test, unlike open(): the file's bytes go to the daemon, so there
    // is nothing useful to do with one without it.
    if (!canOpenNow()) {
        queueForLater({path, true, askKnown});
        return;
    }

    openFileNow(path, askKnown);
}

bool ExternalLinkHandler::eventFilter(QObject* watched, QEvent* event)
{
    if (event->type() == QEvent::FileOpen) {
        // The link is in file(), not url() — Ed2kLinkImporter::linkFromFileOpenEvent()
        // documents which and why. A dropped file yields nothing here and falls through.
        const QString link =
            Ed2kLinkImporter::linkFromFileOpenEvent(*static_cast<QFileOpenEvent*>(event));
        if (!link.isEmpty()) {
            // Off the Apple Event's call stack before anything modal can open.
            QTimer::singleShot(0, this, [this, link] { open(link); });
            return true;
        }

        // The fall-through the importer's header documents, which until now had
        // no consumer: a .nzb double-clicked in Finder arrives as a path here.
        // file(), never url() — an ed2k link comes back empty through url(), and
        // this code path has been bitten by that before.
        const QString path = static_cast<QFileOpenEvent*>(event)->file();
        if ((path.endsWith(QStringLiteral(".nzb"), Qt::CaseInsensitive) || Ed3kLinkActions::isNodeListPath(path) || gui::isEd3kFolderPath(path)
             || (gui::kBitTorrentBuilt && gui::isTorrentFilePath(path)) || gui::isContainerFilePath(path)
             || Collection::hasCollectionExtension(path))
            && QFileInfo(path).isFile()) {
            // Off the Apple Event's call stack, then through the same queue a link
            // uses. Acting here directly dropped the file when this arrived during
            // the splash screen, with no main window yet.
            QTimer::singleShot(0, this, [this, path] { openFile(path); });
            return true;
        }
    }

#ifdef Q_OS_MACOS
    // Clicking the dock icon when the window is hidden should restore it. Elsewhere
    // any window of ours taking focus (MiniMule, a tray menu) would do the same.
    // Not once the exit was confirmed: the shutdown splash activates us, and the window
    // back up got a second Confirm Exit at the final quit.
    if (event->type() == QEvent::ApplicationActivate && m_mainWindow
        && !m_mainWindow->isVisible() && !MainWindow::exitConfirmed()) {
        m_mainWindow->restoreWindow();
    }
#endif

    return QObject::eventFilter(watched, event);
}

void ExternalLinkHandler::openNow(const QString& link, bool askKnown)
{
    if (link == QStringLiteral("emuleqt:versioncheck")) {
        // The reference opens the version-check page in a browser rather than checking
        // in-place (CServerWnd::OnEnLinkServerBox — srchybrid/ServerWnd.cpp:682-695).
        // Tools -> Links -> Version Check is where the in-app manifest check lives.
        QDesktopServices::openUrl(QUrl(QString(kWebsiteUrl)));
        return;
    }

    const bool ed3k = link.startsWith(QStringLiteral("ed3k:"), Qt::CaseInsensitive);
    if (!ed3k && !link.startsWith(QStringLiteral("ed2k:"), Qt::CaseInsensitive)
        && !link.startsWith(QStringLiteral("magnet:"), Qt::CaseInsensitive)) {
        QDesktopServices::openUrl(QUrl::fromUserInput(link));
        return;
    }

#ifdef EMULE_HAVE_BITTORRENT
    // A BitTorrent magnet (btih/btmh, no eD2K hash) goes to the Torrents tab;
    // eD2K magnets, hybrid ones included, stay with the importer below.
    // Without BitTorrent the importer reports it as invalid.
    if (gui::isBitTorrentMagnet(link)) {
        TorrentPanel* panel = m_mainWindow ? m_mainWindow->torrentPanel() : nullptr;
        if (!panel) {
            logError(QStringLiteral("No Torrents panel to add a magnet link to"));
            return;
        }
        // #119: asked as an eD2K link is; added without asking = stays in the background
        if (!m_mainWindow->requireBitTorrent())
            return;
        if (!confirmClickedDownload(tr("Magnet Link"), {gui::magnetDisplayName(link)}))
            return;
        m_mainWindow->switchToTab(MainWindow::TabTorrents);
        // was: if (thePrefs.bringToFrontOnLinkClick()) m_mainWindow->restoreWindow();
        panel->addMagnets({link}, askKnown);
        return;
    }
#endif

    if (ed3k && link.startsWith(QStringLiteral("ed3k:nodes?"), Qt::CaseInsensitive)) {
        // a node list source (bootstrap.md §3): the daemon asks back (askBootstrapSource)
        if (!m_ipc) {
            logWarning(QStringLiteral("Cannot open the ed3k link, no core connection: %1").arg(redactLinkSecret(link)));
            return;
        }
        Ipc::IpcMessage msg(Ipc::IpcMsgType::OpenEd3kNodesLink);
        msg.append(link);
        m_ipc->sendRequest(std::move(msg), [link](const Ipc::IpcMessage& reply) {
            if (reply.type() == Ipc::IpcMsgType::Error)
                logWarning(QStringLiteral("ed3k node list link not taken (%1): %2").arg(reply.fieldString(1), redactLinkSecret(link)));
        });
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:name?"), Qt::CaseInsensitive)) {
        // a readable name (name.md §1.3): resolved by the core, shown, then opened
        if (m_names)
            m_names->open(link);
        else
            logWarning(QStringLiteral("Cannot open the ed3k link, no core connection: %1").arg(redactLinkSecret(link)));
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:room?"), Qt::CaseInsensitive)) {
        // a room (room.md §1.3): the IRC panel asks, joins and shows it. A link with s is a
        // credential: never logged
        IrcPanel* panel = m_mainWindow ? m_mainWindow->ircPanel() : nullptr;
        if (!panel) {
            logWarning(QStringLiteral("No IRC panel to open an ed3k room link in"));
            return;
        }
        m_mainWindow->switchToTab(MainWindow::TabIRC);
        if (thePrefs.bringToFrontOnLinkClick())
            m_mainWindow->restoreWindow();
        panel->openEd3kRoomLink(link);
        return;
    }
    if (ed3k && gui::isEd3kFolderLink(link)) {
        // a set (file-set.md §5.4), or a link of its .ed3kset file: asked first; a link with s
        // is a credential: never logged
        openEd3kSet(link, false);
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:file?"), Qt::CaseInsensitive)) {
        // a plain file (the bt= ones went to the Torrents tab above)
        addEd3kFileLinks({link}, false);
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:live?"), Qt::CaseInsensitive)) {
        // a live channel (live.md §1.3): watched, played from the core's loopback
        watchEd3kLive(link);
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:pass?"), Qt::CaseInsensitive)) {
        // a pass by hand or a voucher (subscription.md §9.3): a credential, never logged
        if (!m_ipc) {
            logWarning(QStringLiteral("Cannot open the ed3k pass link, no core connection"));
            return;
        }
        if (m_mainWindow && thePrefs.bringToFrontOnLinkClick())
            m_mainWindow->restoreWindow();
        Ed3kSetsDialog::addPassLink(m_mainWindow, m_ipc, link);
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:friend?"), Qt::CaseInsensitive)) {
        openEd3kFriend(link);
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:node?"), Qt::CaseInsensitive)) {
        openEd3kNode(link);
        return;
    }
    if (ed3k && link.startsWith(QStringLiteral("ed3k:cache?"), Qt::CaseInsensitive)) {
        addEd3kCache(link);
        return;
    }
    if (ed3k) {
        // was: ToDo: open the other ed3k links (friend, nodes by hand, ...) (done, batch 15:
        // friend, node, cache above, a node list file in openFileNow); was: room (done: IrcPanel);
        // was: file without bt= (done: Ed3kDownloads above); was: set and live (done: Ed3kSetsDialog,
        // openEd3kSet, watchEd3kLive)
        // logWarning(QStringLiteral("Cannot open this ed3k link yet: %1").arg(link));   (was: a secret in the log)
        logWarning(QStringLiteral("Cannot open this ed3k link: %1").arg(redactLinkSecret(link)));
        return;
    }

    // Manual: the user clicked or typed this link, so a completed or cancelled file is a
    // genuine re-download request and is left alone.
    const QPointer<MainWindow> window = m_mainWindow;
    Ed2kLinkImporter::importLinks(
        link, m_ipc, window,
        Ed2kLinkImporter::Source::Manual,
        theUiState.addLinksWithoutConfirm() ? Ed2kLinkImporter::Prompt::Silent : Ed2kLinkImporter::Prompt::Ask,
        [window](const Ed2kLinkImporter::Result& result) {
            // A clicked link that does not parse: say so, never drop it silently (#116).
            // Already redacted by the importer
            for (const QString& bad : result.invalid)
                logError(tr("Invalid eD2K link, not added: %1").arg(bad));
            if (!result.invalid.isEmpty()) {
                StatusBarNotifier::post(tr("%n eD2K link(s) could not be parsed — see the log",
                                           nullptr, static_cast<int>(result.invalid.size())));
            }
            if (window && result.added > 0) {
                window->switchToTab(MainWindow::TabTransfers);
                // #119: added without asking = stays in the background; only a box raises (below)
                // was: if (theUiState.addLinksWithoutConfirm() && thePrefs.bringToFrontOnLinkClick())
                //          window->restoreWindow();
            }
        },
        [window] {
            if (window && thePrefs.bringToFrontOnLinkClick()) {
                window->restoreWindow();
            }
        },
        // MFC OnWMData: the category picked below the search results (EmuleDlg.cpp:1256)
        window && window->searchPanel() ? window->searchPanel()->downloadCategory() : 0);
}

void ExternalLinkHandler::openFileNow(const QString& path, [[maybe_unused]] bool askKnown)
{
    // a link container (.dlc): the Hoster tab
    if (gui::isContainerFilePath(path)) {
#ifdef EMULE_HAVE_HOSTER_JD
        HosterPanel* hoster = m_mainWindow ? m_mainWindow->hosterPanel() : nullptr;
        if (!hoster) {
            logError(QStringLiteral("No Hoster panel to open %1 in").arg(path));
            return;
        }
        if (!m_mainWindow->requireHoster())
            return;
        if (thePrefs.bringToFrontOnLinkClick())
            m_mainWindow->restoreWindow();
        m_mainWindow->switchToTab(MainWindow::TabHoster);
        hoster->openContainerFiles({path});
#else
        logError(QStringLiteral("Built without the hoster resolver, cannot open %1").arg(path));
#endif
        return;
    }
    // bootstrap.md §3 "By hand": a node list file opened
    if (Ed3kLinkActions::isNodeListPath(path)) {
        if (m_mainWindow && thePrefs.bringToFrontOnLinkClick())
            m_mainWindow->restoreWindow();
        Ed3kLinkActions::sendNodeListFile(m_mainWindow, m_ipc, path);
        return;
    }
    // MFC OP_COLLECTION (EmuleDlg.cpp:1327-1349): always to the front, then the viewer
    if (Collection::hasCollectionExtension(path)) {
        if (!m_mainWindow)
            return;
        m_mainWindow->restoreWindow();
        CollectionViewDialog::showForPath(m_ipc, path, m_mainWindow);
        return;
    }
    // a .ed3kset: the files of a folder, as a .torrent is opened
    if (gui::isEd3kFolderPath(path)) {
        if (!m_mainWindow)
            return;
        m_mainWindow->restoreWindow();
        AddEd3kFolderDialog::openFile(m_mainWindow->ed3kFolderContext(), path);
        return;
    }
#ifndef EMULE_HAVE_BITTORRENT
    if (gui::isTorrentFilePath(path)) {
        logError(QStringLiteral("Built without BitTorrent support, cannot add %1").arg(path));
        return;
    }
#else
    if (gui::isTorrentFilePath(path)) {
        TorrentPanel* torrents = m_mainWindow ? m_mainWindow->torrentPanel() : nullptr;
        if (!torrents) {
            logError(QStringLiteral("No Torrents panel to add %1 to").arg(path));
            return;
        }
        if (!m_mainWindow->requireBitTorrent())
            return;
        m_mainWindow->switchToTab(MainWindow::TabTorrents);
        // opened in Finder/Explorer/a file manager: the Add Torrent dialog; a script's
        // command line adds without asking. A dialog wants the window up (tray too).
        if (askKnown) {
            m_mainWindow->restoreWindow();
            torrents->queueAddTorrentPaths({path});
        } else {
            torrents->addTorrentFiles({path}, false);
        }
        return;
    }
#endif

    UsenetPanel* panel = m_mainWindow ? m_mainWindow->usenetPanel() : nullptr;
    if (!panel) {
        logError(QStringLiteral("No Usenet panel to add %1 to").arg(path));
        return;
    }
    if (!m_mainWindow->requireUsenet())
        return;

    // Before the add, not after: the add is asynchronous and may come back asking
    // "download it again?", and that question wants the queue behind it.
    m_mainWindow->switchToTab(MainWindow::TabUsenet);
    panel->addNzbFile(path);
}

void ExternalLinkHandler::flushPending()
{
    if (m_pending.isEmpty() || !canOpenNow())
        return;

    m_pending.release([this](const PendingOpen& item) {
        if (item.isFile)
            openFileNow(item.value, item.askKnown);
        else
            openNow(item.value, item.askKnown);
    });
}

bool ExternalLinkHandler::canOpenNow() const
{
    return m_mainWindow && m_ipc && m_ipc->isConnected();
}

void ExternalLinkHandler::queueForLater(PendingOpen item)
{
    const QString what = item.isFile ? QStringLiteral("File") : QStringLiteral("Link");
    if (!m_pending.push(std::move(item))) {
        logWarning(QStringLiteral("ExternalLinkHandler: queue full, dropping %1")
                       .arg(what.toLower()));
        return;
    }
    logInfo(QStringLiteral("%1 received before the daemon was ready — queued (%2)")
                .arg(argStr(what), argStr(m_pending.size())));
}

void ExternalLinkHandler::askBootstrapSource(const Ipc::IpcMessage& msg)
{
    const qint64 ask = msg.fieldInt(0);
    const QString host = msg.fieldString(1);
    // bootstrap.md §3: the user decides, shown the host name of the URL
    const auto answer = PlainMessageBox::question(
        m_mainWindow, tr("ed3k node list"),
        tr("A link wants to add a source of ed3k node lists:\n\n%1\n\n"
           "Node lists are used only to find the first ed3k nodes. Add this source?")
            .arg(host),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (!m_ipc)
        return;
    Ipc::IpcMessage reply(Ipc::IpcMsgType::AnswerEd3kBootstrapAsk);
    reply.append(ask);
    reply.append(answer == QMessageBox::Yes);
    m_ipc->sendRequest(std::move(reply));
}

void ExternalLinkHandler::openEd3kSet(const QString& link, bool noWebsite)
{
    if (!m_ipc) {
        logWarning(QStringLiteral("Cannot open the ed3k set link, no core connection"));
        return;
    }
    const QUrlQuery query = ed3kQuery(link);
    if (m_mainWindow && query.queryItemValue(QStringLiteral("paid")) != QLatin1String("1")) {
        // file-set.md §2.3: nothing downloads before the user says so
        if (thePrefs.bringToFrontOnLinkClick())
            m_mainWindow->restoreWindow();
        auto ctx = m_mainWindow->ed3kFolderContext();
        ctx.offerWebsite = !noWebsite;
        AddEd3kFolderDialog::openLink(ctx, link);
        return;
    }
    // a paid one is followed first: its files open with a pass (Ed3kSetsDialog)
    QPointer<MainWindow> window = m_mainWindow;
    const QString name = query.queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
    // file-set.md §2.3: nothing downloads before the user says so
    const QString text = noWebsite ? tr("This ed3k set is no website. Follow it?")
                                   : tr("Follow this ed3k set%1?\n\nIts files go to a folder of the set's own, below the incoming folder.")
                                         .arg(name.isEmpty() ? QString() : QStringLiteral(" \"%1\"").arg(name));
    const auto choice = Ed3kSetsDialog::askFollow(window, m_ipc, text, !noWebsite);
    if (!choice || !m_ipc)
        return;
    if (choice->website) {
        // name.md §6.1: the website server follows it for the user; no website: it offers it back
        m_ipc->requestEd3kSetSite(link, [](const Ipc::IpcMessage& reply) {
            const QString url = reply.fieldMap(1).value(QStringLiteral("url")).toString();
            if (reply.fieldBool(0) && !url.isEmpty())
                QDesktopServices::openUrl(QUrl(url));
            else
                logWarning(QStringLiteral("ed3k: no website server to open the set in"));
        });
        return;
    }
    const int policy = choice->policy;
    const QPointer<IpcClient> ipc = m_ipc;
    m_ipc->followEd3kSet(link, policy, choice->exts, choice->dir, [window, ipc, policy](const Ipc::IpcMessage& reply) {
        if (!reply.fieldBool(0)) {
            const QString why = reply.fieldMap(1).value(QStringLiteral("error")).toString();
            if (window)
                ScrollMessageBox::open(QMessageBox::Warning, window, tr("ed3k set"),
                                       why.isEmpty() ? tr("The set could not be followed.") : why, Qt::PlainText);
            return;
        }
        if (!window)
            return;
        if (thePrefs.bringToFrontOnLinkClick())
            window->restoreWindow();
        if (policy == 0)
            Ed3kSetsDialog::showDialog(window, ipc)->selectSet(reply.fieldMap(1).value(QStringLiteral("id")).toInteger());
        else
            window->switchToTab(MainWindow::TabTransfers);
    });
}

void ExternalLinkHandler::watchEd3kLive(const QString& link)
{
    if (!m_ipc) {
        logWarning(QStringLiteral("Cannot open the ed3k live link, no core connection"));
        return;
    }
    QPointer<MainWindow> window = m_mainWindow;
    const QPointer<IpcClient> ipc = m_ipc;
    // shown as a channel file's watch is (Ed3kLiveWatch, batch 14); was inline:
    //     if (!reply.fieldBool(0)) { QMessageBox::warning(window, tr("ed3k live stream"), why or
    //         tr("The stream could not be watched.")); return; }
    //     if (!url.isEmpty() && ipc && ipc->isLocalConnection()) QDesktopServices::openUrl(QUrl(url));
    //     if (window) Ed3kSetsDialog::showDialog(window, ipc, Ed3kSetsDialog::TabLive);
    m_ipc->watchEd3kLive(link, [window, ipc](const Ipc::IpcMessage& reply) { Ed3kLiveWatch::showReply(window, ipc, reply); });
}

void ExternalLinkHandler::onEd3kSetOffered(const Ipc::IpcMessage& msg)
{
    openEd3kSet(msg.fieldString(0), true);
}

void ExternalLinkHandler::askEd3kJoinFiles(const Ipc::IpcMessage& msg)
{
    // non-modal: found in the background, answered when the user likes
    auto* dlg = new Ed3kJoinFilesDialog(m_ipc, msg, m_mainWindow);
    dlg->show();
}

void ExternalLinkHandler::askEd3kPassScopes(const Ipc::IpcMessage& msg)
{
    Ed3kSetsDialog::askPassScopes(m_mainWindow, m_ipc, msg.fieldString(0), msg.fieldString(1), int(msg.fieldInt(2)));
}

void ExternalLinkHandler::askEd3kSitePost(const Ipc::IpcMessage& msg)
{
    const QCborMap post = msg.fieldMap(0);
    const qint64 id = post.value(QStringLiteral("id")).toInteger();
    const QString title = post.value(QStringLiteral("title")).toString();
    const QString authorKey = post.value(QStringLiteral("authorKey")).toString();
    const QString certName = post.value(QStringLiteral("certName")).toString();
    QStringList lines;
    for (const auto& v : post.value(QStringLiteral("files")).toArray()) {
        const QCborMap f = v.toMap();
        lines << QStringLiteral("%1 (%2)").arg(f.value(QStringLiteral("path")).toString(),
                                              formatByteSize(quint64(f.value(QStringLiteral("size")).toInteger())));
    }
    // the site's own words (title, paths) as plain text only
    QString text = tr("A page of the ed3k website \"%1\" wants to publish a post as you:").arg(title.isEmpty() ? tr("(no title)") : title);
    text += QStringLiteral("\n\n") + lines.join(QLatin1Char('\n')) + QStringLiteral("\n\n");
    text += authorKey.isEmpty() ? tr("It is signed with a new key of its own for this site.")
                                : tr("It is signed with your author key for this site:\n%1").arg(authorKey);
    if (!certName.isEmpty())
        text += QLatin1Char('\n') + tr("Certified name: %1").arg(certName);
    text += QStringLiteral("\n\n") + tr("The files are shared and found by everyone who opens the site. Publish it?");
    // non-modal: the browser goes on; the post waits in the core for an hour
    auto* box = new QMessageBox(QMessageBox::Question, tr("Post to an ed3k website"), text, QMessageBox::NoButton, m_mainWindow);
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    QPushButton* publish = box->addButton(tr("Publish"), QMessageBox::AcceptRole);
    box->addButton(tr("Discard"), QMessageBox::RejectRole);
    QPointer<MainWindow> window = m_mainWindow;
    QPointer<IpcClient> ipc = m_ipc;
    connect(box, &QMessageBox::buttonClicked, this, [window, ipc, publish, id](QAbstractButton* b) {
        if (!ipc)
            return;
        Ipc::IpcMessage req(Ipc::IpcMsgType::AnswerEd3kSitePost);
        req.append(id);
        req.append(b == publish);
        ipc->sendRequest(std::move(req), [window](const Ipc::IpcMessage& r) {
            if (r.fieldBool(0) || !window)
                return;
            AsyncMessageBox::warning(window, tr("Post to an ed3k website"),
                                     r.fieldMap(1).value(QStringLiteral("error")).toString());
        });
    });
    ModalHost::open(box);
}

void ExternalLinkHandler::tellEd3kSetVersion(const Ipc::IpcMessage& msg)
{
    const qint64 id = msg.fieldInt(0);
    const QString title = msg.fieldString(1);
    const qint64 seq = msg.fieldInt(2);
    const auto added = msg.fieldArray(3).size();
    const auto changed = msg.fieldArray(4).size();
    // non-modal: a new version is no reason to stop what the user does
    auto* box = new QMessageBox(QMessageBox::Information, tr("ed3k set"),
                                tr("Version %1 of the ed3k set \"%2\" is here: %3 new and %4 changed file(s).")
                                    .arg(argStr(seq),
                                         argStr(title),
                                         argStr(added),
                                         argStr(changed)),
                                QMessageBox::NoButton, m_mainWindow);
    box->setTextFormat(Qt::PlainText);   // the title is the author's
    box->setAttribute(Qt::WA_DeleteOnClose);
    QPushButton* show = box->addButton(tr("Show"), QMessageBox::AcceptRole);
    box->addButton(tr("Later"), QMessageBox::RejectRole);
    QPointer<MainWindow> window = m_mainWindow;
    const QPointer<IpcClient> ipc = m_ipc;
    connect(box, &QMessageBox::buttonClicked, this, [window, ipc, show, id](QAbstractButton* b) {
        if (b == show && window && ipc)
            Ed3kSetsDialog::showDialog(window, ipc)->selectSet(id);
    });
    ModalHost::open(box);
}

void ExternalLinkHandler::openEd3kFriend(const QString& link)
{
    // friend.md §3: never added without the user; §2: an `s` link is a credential (not logged)
    MessagesPanel* panel = m_mainWindow ? m_mainWindow->messagesPanel() : nullptr;
    if (!panel || !m_ipc) {
        logWarning(QStringLiteral("No Messages panel to add an ed3k friend link to"));
        return;
    }
    m_mainWindow->switchToTab(MainWindow::TabMessages);
    if (thePrefs.bringToFrontOnLinkClick())
        m_mainWindow->restoreWindow();
    panel->addEd3kFriendLink(link);
}

void ExternalLinkHandler::openEd3kNode(const QString& link)
{
    if (!m_ipc) {
        logWarning(QStringLiteral("Cannot open the ed3k node link, no core connection"));
        return;
    }
    // Protocol.md §13.2: id (32 hex) and one ep per family; the core checks them
    const QUrlQuery q = ed3kQuery(link);
    const QString id = q.queryItemValue(QStringLiteral("id"));
    const QStringList eps = q.allQueryItemValues(QStringLiteral("ep"), QUrl::FullyDecoded);
    if (id.isEmpty() || eps.isEmpty()) {
        PlainMessageBox::warning(m_mainWindow, tr("ed3k node"), errorText(-10));
        return;
    }
    if (PlainMessageBox::question(m_mainWindow, tr("ed3k node"),
                              tr("Use node %1 at %2 to find ed3k nodes?").arg(id.left(8), eps.join(QStringLiteral(", "))),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes)
            != QMessageBox::Yes
        || !m_ipc)
        return;
    Ipc::IpcMessage msg(Ipc::IpcMsgType::OpenEd3kNodeLink);
    msg.append(link);
    QPointer<MainWindow> window = m_mainWindow;
    m_ipc->sendRequest(std::move(msg), [window](const Ipc::IpcMessage& reply) {
        if (reply.type() == Ipc::IpcMsgType::Result && reply.fieldBool(0))
            return;
        ScrollMessageBox::open(QMessageBox::Warning, window, tr("ed3k node"),
                               tr("The node was not used.\n\n%1").arg(replyError(reply)), Qt::PlainText);
    });
}

void ExternalLinkHandler::addEd3kCache(const QString& link)
{
    if (!m_ipc) {
        logWarning(QStringLiteral("Cannot open the ed3k cache link, no core connection"));
        return;
    }
    // http-source.md §4.1: MUST ask, shown the server; the key is never shown nor logged
    const QUrlQuery q = ed3kQuery(link);
    const QUrl url(q.queryItemValue(QStringLiteral("url"), QUrl::FullyDecoded));
    const QString dn = q.queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
    const QString kid = q.queryItemValue(QStringLiteral("kid"), QUrl::FullyDecoded);
    if (!url.isValid() || url.host().isEmpty()) {
        PlainMessageBox::warning(m_mainWindow, tr("ed3k cache server"), errorText(-10));
        return;
    }
    QString what = url.host();
    if (!dn.isEmpty())
        what = QStringLiteral("%1 (%2)").arg(dn, what);
    QString text = tr("A link wants to add an ed3k cache server:\n\n%1").arg(what);
    if (!kid.isEmpty())
        text += QLatin1Char('\n') + tr("Upload key: %1").arg(kid);
    if (url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0)
        text += QStringLiteral("\n\n")
                + tr("Warning: this cache server uses unencrypted HTTP, which exposes the upload key in transit.");
    text += QStringLiteral("\n\n") + tr("Parts of the files you share may be uploaded there with this key. Add this cache server?");
    if (PlainMessageBox::question(m_mainWindow, tr("ed3k cache server"), text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
            != QMessageBox::Yes
        || !m_ipc)
        return;
    Ipc::IpcMessage msg(Ipc::IpcMsgType::AddEd3kCacheLink);
    msg.append(link);
    QPointer<MainWindow> window = m_mainWindow;
    const QString host = url.host();
    m_ipc->sendRequest(std::move(msg), [window, host](const Ipc::IpcMessage& reply) {
        if (reply.type() == Ipc::IpcMsgType::Result && reply.fieldBool(0)) {
            logInfo(QStringLiteral("ed3k cache server %1 added").arg(host));
            return;
        }
        ScrollMessageBox::open(QMessageBox::Warning, window, tr("ed3k cache server"),
                               tr("The cache server was not added.\n\n%1").arg(replyError(reply)), Qt::PlainText);
    });
}

void ExternalLinkHandler::addEd3kFileLinks(const QStringList& links, bool confirmed)
{
    if (links.isEmpty())
        return;
    // the daemon parses them (parseFileLink) and downloads them (Ed3kDownloads), shown in Transfers
    if (!m_ipc) {
        for (const QString& link : links)
            logWarning(QStringLiteral("Cannot open the ed3k link, no core connection: %1").arg(redactLinkSecret(link)));
        return;
    }
    // #119: asked as an eD2K link is, known and cancelled files included
    if (!confirmed) {
        Ed2kLinkImporter::checkEd3kFileLinks(
            links, m_ipc, m_mainWindow,
            theUiState.addLinksWithoutConfirm() ? Ed2kLinkImporter::Prompt::Silent : Ed2kLinkImporter::Prompt::Ask,
            [self = QPointer(this)](const QStringList& wanted) {
                if (self)
                    self->addEd3kFileLinks(wanted, true);
            },
            [window = m_mainWindow] {
                if (window && thePrefs.bringToFrontOnLinkClick())
                    window->restoreWindow();
            });
        return;
    }
    // one box for all links not taken, once the last reply is in
    struct Batch {
        qsizetype pending = 0;
        bool added = false;
        QStringList errors;
    };
    const auto batch = std::make_shared<Batch>();
    batch->pending = links.size();
    const QPointer<MainWindow> window = m_mainWindow;
    for (const QString& link : links) {
        m_ipc->addEd3kDownloadLink(link, 0, thePrefs.addNewFilesPaused(), [window, link, batch](const Ipc::IpcMessage& reply) {
            if (reply.type() != Ipc::IpcMsgType::Result || !reply.fieldBool(0)) {
                QString why = reply.fieldMap(1).value(QStringLiteral("error")).toString();
                logWarning(QStringLiteral("ed3k file link not taken (%1): %2").arg(why, redactLinkSecret(link)));
                if (why.isEmpty())
                    why = tr("The ed3k link could not be added.");
                const QString name = ed3kQuery(link).queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
                batch->errors << (name.isEmpty() ? why : QStringLiteral("%1: %2").arg(name, why));
            } else if (!std::exchange(batch->added, true) && window) {
                // #119: no raise; a confirmation already raised before its box
                window->switchToTab(MainWindow::TabTransfers);
            }
            if (--batch->pending == 0 && !batch->errors.isEmpty() && window)
                ScrollMessageBox::open(QMessageBox::Warning, window, tr("ed3k link"), batch->errors.join(u'\n'), Qt::PlainText);
        });
    }
}

bool ExternalLinkHandler::confirmClickedDownload(const QString& title, const QStringList& names)
{
    if (theUiState.addLinksWithoutConfirm())
        return true;  // #119: no box, so no raise either
    if (m_mainWindow && thePrefs.bringToFrontOnLinkClick())
        m_mainWindow->restoreWindow();
    QStringList what = names;
    for (QString& name : what) {
        if (name.isEmpty())
            name = tr("(no name)");
    }
    return ScrollMessageBox::question(m_mainWindow, title,
                                      tr("Do you want to download the following file(s)?\n\n%1").arg(what.join(u'\n')),
                                      QMessageBox::Yes | QMessageBox::No)
        == QMessageBox::Yes;
}

} // namespace eMule
