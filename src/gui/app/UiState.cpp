#include "pch.h"
/// @file UiState.cpp
/// @brief GUI layout state — reads/writes its own uistate.yml file.

#include "app/UiState.h"

#include <QAbstractItemView>
#include <QBitArray>
#include <QDataStream>
#include <QHash>
#include <QItemSelectionModel>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QMainWindow>
#include <QScreen>
#include <QSettings>
#include <QStyle>
#include <QWindow>

#if QT_CONFIG(xcb)
#include <QLibrary>
#endif

#include <yaml-cpp/yaml.h>

#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/OwnerOnly.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <tuple>

namespace eMule {

UiState theUiState;

// ---------------------------------------------------------------------------
// YAML helpers
// ---------------------------------------------------------------------------

/// Wayland: a client neither knows nor sets its position, the compositor places it.
static bool canPlaceWindows()
{
    return !QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
}

/// Asks the X11 window manager to move the client area to @p pos (_NET_MOVERESIZE_WINDOW).
/// Not setGeometry(): KWin pushes that back into the screen, as it does on the first show.
static void requestX11Position(const QWidget* window, const QPoint& pos)
{
#if QT_CONFIG(xcb)
    // libxcb is loaded already (Qt's xcb plugin): resolved here, no build dependency
    struct Cookie { unsigned int sequence; };
    struct AtomReply { quint8 type, pad; quint16 sequence; quint32 length; quint32 atom; };
    struct ScreenIterator { const quint32* data; int rem; int index; };   // a screen starts with its root
    struct ClientMessage { quint8 type, format; quint16 sequence; quint32 window, atom; quint32 data[5]; };
    static_assert(sizeof(ClientMessage) == 32);

    const auto* x11 = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    xcb_connection_t* conn = x11 ? x11->connection() : nullptr;
    QLibrary xcb(QStringLiteral("xcb"), 1);
    const auto internAtom = reinterpret_cast<Cookie (*)(xcb_connection_t*, quint8, quint16, const char*)>(
        xcb.resolve("xcb_intern_atom"));
    const auto atomReply = reinterpret_cast<AtomReply* (*)(xcb_connection_t*, Cookie, void**)>(
        xcb.resolve("xcb_intern_atom_reply"));
    const auto getSetup = reinterpret_cast<const void* (*)(xcb_connection_t*)>(xcb.resolve("xcb_get_setup"));
    const auto screens = reinterpret_cast<ScreenIterator (*)(const void*)>(
        xcb.resolve("xcb_setup_roots_iterator"));
    const auto sendEvent = reinterpret_cast<Cookie (*)(xcb_connection_t*, quint8, quint32, quint32, const char*)>(
        xcb.resolve("xcb_send_event"));
    const auto flush = reinterpret_cast<int (*)(xcb_connection_t*)>(xcb.resolve("xcb_flush"));
    if (!conn || !internAtom || !atomReply || !getSetup || !screens || !sendEvent || !flush)
        return;

    constexpr QByteArrayView kName("_NET_MOVERESIZE_WINDOW");
    const std::unique_ptr<AtomReply, decltype(&std::free)> atom(
        atomReply(conn, internAtom(conn, 0, quint16(kName.size()), kName.data()), nullptr), &std::free);
    const ScreenIterator screen = screens(getSetup(conn));
    if (!atom || !screen.data)
        return;

    // Native pixels, scaled around the screen's own origin as Qt does
    const qreal dpr = window->devicePixelRatio();
    const QPoint origin = window->screen()->geometry().topLeft();
    const QPoint native = origin + ((pos - origin) * dpr);

    constexpr quint32 kClientMessage = 33;
    constexpr quint32 kStaticGravity = 10;                       // x, y = client area, not the frame
    constexpr quint32 kHasXY = (1u << 8) | (1u << 9);
    constexpr quint32 kFromApplication = 1u << 12;
    constexpr quint32 kSubstructureMask = (1u << 19) | (1u << 20);   // notify, redirect
    const ClientMessage msg{kClientMessage, 32, 0, quint32(window->winId()), atom->atom,
                            {kStaticGravity | kHasXY | kFromApplication,
                             quint32(native.x()), quint32(native.y()), 0, 0}};
    sendEvent(conn, 0, *screen.data, kSubstructureMask, reinterpret_cast<const char*>(&msg));
    flush(conn);
#else
    Q_UNUSED(window)
    Q_UNUSED(pos)
#endif
}

/// X11: window managers push a window that opens partly off screen fully into it. Asks for
/// the saved place again after the first real show (#339). Works on KWin, Xfwm4 and Openbox;
/// Mutter and Metacity refuse any program's request, only the user can move it there.
class PlacementRestorer : public QObject {
public:
    PlacementRestorer(QMainWindow* window, const QRect& rect, const QList<int>& layout)
        : QObject(window), m_window(window), m_rect(rect), m_layout(layout)
    {
        window->installEventFilter(this);
    }

    bool eventFilter(QObject* obj, QEvent* event) override
    {
        if (obj == m_window) {
            if (event->type() == QEvent::Show && m_window->windowHandle())
                m_window->windowHandle()->installEventFilter(this);   // no native window before
            else if (event->type() == QEvent::Move && m_opened)
                putBackLater();
        } else if (event->type() == QEvent::Expose && !m_opened
                   && m_window->windowHandle()->isExposed() && !m_window->isMinimized()) {
            // KWin: the push is reported only after the expose, so watch for it
            m_opened = true;
            putBackLater();
            QTimer::singleShot(kSettleMs, this, &QObject::deleteLater);
        }
        return false;
    }

private:
    static constexpr int kSettleMs = 700;
    static constexpr int kMaxTries = 3;   // no endless fight with a window manager that insists

    void putBackLater()
    {
        // Queued: not from inside the event that reports the move
        QTimer::singleShot(0, this, [this] { putBack(); });
    }

    void putBack()
    {
        // Maximized or other screens by now: the window manager's place stays
        if (m_tries >= kMaxTries || m_window->geometry().topLeft() == m_rect.topLeft()
            || m_window->isMaximized() || m_window->isFullScreen() || m_window->isMinimized()
            || UiState::screenLayout() != m_layout)
            return;
        ++m_tries;
        requestX11Position(m_window, m_rect.topLeft());
    }

    QMainWindow* m_window;
    QRect m_rect;
    QList<int> m_layout;
    int m_tries = 0;
    bool m_opened = false;
};

/// By UiState::PortNetwork
static constexpr const char* kSeenPortsKeys[] = {"ed2kPortsSeen", "ed3kPortSeen"};

static QList<int> readIntList(const YAML::Node& node, const char* key)
{
    QList<int> result;
    if (auto n = node[key]; n && n.IsSequence()) {
        for (const auto& item : n)
            result.append(item.as<int>(0));
    }
    return result;
}

static void writeIntList(YAML::Emitter& out, const char* key, const QList<int>& list)
{
    out << YAML::Key << key << YAML::Value << YAML::Flow << YAML::BeginSeq;
    for (int v : list)
        out << v;
    out << YAML::EndSeq;
}

/// The file's YAML, a save still queued on the background writer read instead; Null when
/// missing. Via QFile: YAML::LoadFile opens the ANSI code page path on Windows (non-ASCII
/// profile folders failed).
static YAML::Node loadQueued(const QString& path)
{
    const auto raw = BackgroundFileWriter::readFile(path);
    return raw ? YAML::Load(raw->toStdString()) : YAML::Node();
}

/// "auto" stands for an invalid QColor — the tray meter slot, which follows the
/// system colour scheme until the user picks something.
static constexpr const char* kAutoColor = "auto";

static QColor readColor(const YAML::Node& node, const QColor& fallback)
{
    const auto text = QString::fromStdString(node.as<std::string>(std::string{}));
    if (text.isEmpty())
        return fallback;
    if (text == QLatin1StringView(kAutoColor))
        return {};
    const QColor c(text);
    return c.isValid() ? c : fallback;
}

// ---------------------------------------------------------------------------
// load / save
// ---------------------------------------------------------------------------

void UiState::load(const QString& configDir)
{
    m_configDir = configDir;
    const QString path = configDir + QStringLiteral("/uistate.yml");

    try {
        YAML::Node root = loadQueued(path);
        if (!root.IsMap())
            root = YAML::Node(YAML::NodeType::Map);   // empty file: defaults, still import below

        m_serverSplitSizes     = readIntList(root, "serverSplitSizes");
        m_serverHorzSplitSizes = readIntList(root, "serverHorzSplitSizes");
        m_kadSplitSizes        = readIntList(root, "kadSplitSizes");
        m_ed3kKadSplitSizes    = readIntList(root, "ed3kKadSplitSizes");
        m_transferSplitSizes   = readIntList(root, "transferSplitSizes");
        m_sharedHorzSplitSizes = readIntList(root, "sharedHorzSplitSizes");
        m_sharedVertSplitSizes = readIntList(root, "sharedVertSplitSizes");
        m_messagesSplitSizes   = readIntList(root, "messagesSplitSizes");
        m_ircSplitSizes        = readIntList(root, "ircSplitSizes");
        m_statsSplitSizes      = readIntList(root, "statsSplitSizes");
        m_statsGraphSplitSizes = readIntList(root, "statsGraphSplitSizes");
        m_torrentSplitSizes    = readIntList(root, "torrentSplitSizes");
        m_torrentFilter        = root["torrentFilter"].as<int>(m_torrentFilter);
        m_torrentPaneTab       = root["torrentPaneTab"].as<int>(m_torrentPaneTab);
        m_kadNetworkTab        = root["kadNetworkTab"].as<int>(m_kadNetworkTab);
        m_hosterFilter         = root["hosterFilter"].as<int>(m_hosterFilter);
        m_sharedNetworkFilter  = root["sharedNetworkFilter"].as<int>(m_sharedNetworkFilter);

        m_windowWidth      = root["windowWidth"].as<int>(m_windowWidth);
        m_windowHeight     = root["windowHeight"].as<int>(m_windowHeight);
        if (root["windowX"] && root["windowY"])
            m_windowPos = QPoint(root["windowX"].as<int>(0), root["windowY"].as<int>(0));
        m_windowScreens    = readIntList(root, "windowScreens");
        m_windowMaximized  = root["windowMaximized"].as<bool>(m_windowMaximized);
        m_optionsLastPage  = root["optionsLastPage"].as<int>(m_optionsLastPage);
        if (auto ds = root["dialogSizes"]; ds && ds.IsMap()) {
            for (const auto& pair : ds) {
                const auto& v = pair.second;
                if (!v.IsSequence() || v.size() != 2)
                    continue;
                const QSize size(v[0].as<int>(0), v[1].as<int>(0));
                if (size.width() > 0 && size.height() > 0)
                    m_dialogSizes[QString::fromStdString(pair.first.as<std::string>())] = size;
            }
        }
        // older builds: one folder for all of these
        if (const auto dir = QString::fromStdString(root["metaFileSaveDir"].as<std::string>(std::string{})); !dir.isEmpty())
            for (const char* key : {"torrentSave", "nzbSave", "containerSave", "linkListSave"})
                m_dialogFolders[QString::fromLatin1(key)] = dir;
        if (auto df = root["dialogFolders"]; df && df.IsMap())
            for (const auto& pair : df)
                m_dialogFolders[QString::fromStdString(pair.first.as<std::string>())] =
                    QString::fromStdString(pair.second.as<std::string>(std::string{}));
        if (auto tc = root["torrentCreator"]; tc && tc.IsMap())
            for (const auto& pair : tc)
                m_torrentCreator[QString::fromStdString(pair.first.as<std::string>())] =
                    QString::fromStdString(pair.second.as<std::string>(std::string{}));
        if (auto rr = root["roomReadUpTo"]; rr && rr.IsMap())
            for (const auto& pair : rr)
                m_roomReadUpTo[QString::fromStdString(pair.first.as<std::string>())] = pair.second.as<int64_t>(0);
        if (auto ct = root["closedRoomTabs"]; ct && ct.IsSequence()) {
            m_closedRoomTabs.clear();
            for (const auto& item : ct)
                m_closedRoomTabs << QString::fromStdString(item.as<std::string>(std::string{}));
        }
        if (auto rs = root["recentSmileys"]; rs && rs.IsSequence()) {
            m_recentSmileys.clear();
            for (const auto& item : rs)
                m_recentSmileys << QString::fromStdString(item.as<std::string>(std::string{}));
        }
        if (auto mr = root["mutedRooms"]; mr && mr.IsSequence()) {
            m_mutedRooms.clear();
            for (const auto& item : mr)
                m_mutedRooms << QString::fromStdString(item.as<std::string>(std::string{}));
        }
        if (auto mc = root["mutedIrcChannels"]; mc && mc.IsSequence()) {
            m_mutedIrcChannels.clear();
            for (const auto& item : mc)
                m_mutedIrcChannels << QString::fromStdString(item.as<std::string>(std::string{}));
        }
        // Older builds kept only the options dialog's size, under keys of its own
        if (const QSize legacy(root["optionsWidth"].as<int>(0), root["optionsHeight"].as<int>(0));
            legacy.width() > 0 && legacy.height() > 0 && !m_dialogSizes.contains(QStringLiteral("OptionsDialog")))
            m_dialogSizes.insert(QStringLiteral("OptionsDialog"), legacy);
        m_lastVersionCheck = root["lastVersionCheck"].as<int64_t>(m_lastVersionCheck);
        m_lastPeerNotice = root["lastPeerNotice"].as<int64_t>(m_lastPeerNotice);
        m_coreNewerNotice = QString::fromStdString(root["coreNewerNotice"].as<std::string>(std::string{}));
        m_associateNzbFiles = root["associateNzbFiles"].as<bool>(m_associateNzbFiles);
        m_associateTorrentFiles = root["associateTorrentFiles"].as<bool>(m_associateTorrentFiles);
        m_associateDlcFiles = root["associateDlcFiles"].as<bool>(m_associateDlcFiles);
        m_clickNLoad = root["clickNLoad"].as<bool>(m_clickNLoad);
        m_hosterRenewAsk = root["hosterRenewAsk"].as<bool>(m_hosterRenewAsk);
        if (auto ra = root["hosterRenewAsked"]; ra && ra.IsMap())
            for (const auto& pair : ra)
                m_hosterRenewAsked[QString::fromStdString(pair.first.as<std::string>())] = pair.second.as<int64_t>(0);
        if (const int port = root["clickNLoadPort"].as<int>(m_clickNLoadPort); port > 0 && port <= 65535)
            m_clickNLoadPort = static_cast<quint16>(port);
        if (const auto ed2k = root["associateEd2kLinks"]; ed2k && ed2k.IsScalar())
            m_associateEd2kLinks = ed2k.as<bool>();
        if (const auto applied = root["appliedFileTypes"]; applied && applied.IsScalar())
            m_appliedFileTypes = applied.as<int>();
        m_portableMode = root["portableMode"].as<bool>(m_portableMode);
        m_replacedAssociations.clear();
        if (const auto replaced = root["replacedAssociations"]; replaced && replaced.IsMap())
            for (const auto& pair : replaced)
                m_replacedAssociations[QString::fromStdString(pair.first.as<std::string>())] =
                    QString::fromStdString(pair.second.as<std::string>(std::string{}));
        if (const auto menu = root["menuEntry"]; menu && menu.IsScalar())
            m_menuEntry = menu.as<bool>();
        m_addLinksWithoutConfirm = root["addLinksWithoutConfirm"].as<bool>(m_addLinksWithoutConfirm);
        m_knownLinkPopup = root["knownLinkPopup"].as<bool>(m_knownLinkPopup);
        m_miniMuleAutoClose = root["miniMuleAutoClose"].as<bool>(m_miniMuleAutoClose);
        m_firstStartWizardDone = root["firstStartWizardDone"].as<bool>(m_firstStartWizardDone);
        if (const auto core = root["remoteCore"]; core && core.IsMap()) {
            const int port = core["port"].as<int>(0);
            m_remoteCore = {};
            if (port > 0 && port <= 65535) {
                m_remoteCore.host = QString::fromStdString(core["host"].as<std::string>(std::string{}));
                m_remoteCore.port = static_cast<quint16>(port);
                m_remoteCore.token = QString::fromStdString(core["token"].as<std::string>(std::string{}));
            }
        }
        if (const auto lang = root["language"]; lang && lang.IsScalar())
            m_language = QString::fromStdString(lang.as<std::string>());
        m_dateFormat = std::clamp(root["dateFormat"].as<int>(m_dateFormat), 0, 2);
        m_startCount = root["startCount"].as<int>(m_startCount);
        m_lowIdHintDisabled = root["lowIdHintDisabled"].as<bool>(m_lowIdHintDisabled);
        m_lowIdHintResets = root["lowIdHintResets"].as<int>(m_lowIdHintResets);
        for (size_t i = 0; i < m_seenPorts.size(); ++i) {
            const auto node = root[kSeenPortsKeys[i]];
            if (!node || !node.IsMap())
                continue;
            m_seenPorts[i] = {QString::fromStdString(node["core"].as<std::string>(std::string{})),
                              node["tcp"].as<int>(0), node["udp"].as<int>(0),
                              node["open"].as<bool>(false), node["moved"].as<bool>(false)};
        }
        m_showCountryFlags = root["showCountryFlags"].as<bool>(m_showCountryFlags);
        m_systemFileIcons = root["systemFileIcons"].as<bool>(m_systemFileIcons);
        m_showTaskbarProgress = root["showTaskbarProgress"].as<bool>(m_showTaskbarProgress);
        m_mainAlwaysOnTop = root["mainAlwaysOnTop"].as<bool>(m_mainAlwaysOnTop);
        m_showDownloadStatusFilter = root["showDownloadStatusFilter"].as<bool>(m_showDownloadStatusFilter);
        m_downloadSortHistory = root["downloadSortHistory"].as<bool>(m_downloadSortHistory);
        // column + 1, negative = descending
        m_downloadSortHistoryKeys.clear();
        for (int v : readIntList(root, "downloadSortHistoryKeys")) {
            if (v != 0)
                m_downloadSortHistoryKeys.append({std::abs(v) - 1,
                                                  v < 0 ? Qt::DescendingOrder : Qt::AscendingOrder});
        }
        m_showTorrentStatusFilter = root["showTorrentStatusFilter"].as<bool>(m_showTorrentStatusFilter);
        m_showHosterStatusFilter = root["showHosterStatusFilter"].as<bool>(m_showHosterStatusFilter);
        m_showHosterProxyCache = root["showHosterProxyCache"].as<bool>(m_showHosterProxyCache);
        m_hosterAddPaused = root["hosterAddPaused"].as<bool>(m_hosterAddPaused);
        m_grabberAddPaused = root["grabberAddPaused"].as<bool>(m_grabberAddPaused);
        m_hosterAddDir = QString::fromStdString(root["hosterAddDir"].as<std::string>(std::string()));
        m_grabberAddDir = QString::fromStdString(root["grabberAddDir"].as<std::string>(std::string()));
        m_grabberExpandMaxLinks = std::max(0, root["grabberExpandMaxLinks"].as<int>(m_grabberExpandMaxLinks));
        m_downloadStatusFilter = root["downloadStatusFilter"].as<int>(m_downloadStatusFilter);
        m_transferNetworkFilters = readIntList(root, "transferNetworkFilters");
        m_kadAutoShowLookups = root["kadAutoShowLookups"].as<bool>(m_kadAutoShowLookups);
        m_kadListAutoScroll = root["kadListAutoScroll"].as<bool>(m_kadListAutoScroll);
        m_closedSidebars.clear();
        if (auto cs = root["closedSidebars"]; cs && cs.IsSequence())
            for (const auto& item : cs)
                m_closedSidebars << QString::fromStdString(item.as<std::string>(std::string{}));
        else if (!root["showDownloadToolbar"].as<bool>(true))   // before the other windows had one
            m_closedSidebars << QStringLiteral("transfers");
        m_toolbarButtonStyle = root["toolbarButtonStyle"].as<int>(m_toolbarButtonStyle);
        m_colorScheme = std::clamp(root["colorScheme"].as<int>(m_colorScheme), 0, 2);
        m_fontScalePercent = std::clamp(root["fontScalePercent"].as<int>(m_fontScalePercent), 80, 200);
        m_speedGraphBackground = std::clamp(root["speedGraphBackground"].as<int>(m_speedGraphBackground), 0, 2);

        m_toolbarSkinPath = QString::fromStdString(
            root["toolbarSkinPath"].as<std::string>(std::string{}));
        m_skinProfilePath = QString::fromStdString(
            root["skinProfilePath"].as<std::string>(std::string{}));
        m_searchShowUsenet = root["searchShowUsenet"].as<bool>(m_searchShowUsenet);
        m_searchShowKad = root["searchShowKad"].as<bool>(m_searchShowKad);
        m_searchShowTorrent = root["searchShowTorrent"].as<bool>(m_searchShowTorrent);
        m_searchShowWeb = root["searchShowWeb"].as<bool>(m_searchShowWeb);
        m_searchHideRelatedContent = root["searchHideRelatedContent"].as<bool>(m_searchHideRelatedContent);
        m_searchCompleteOnly = root["searchCompleteOnly"].as<bool>(m_searchCompleteOnly);
        m_searchMergeNetworks = root["searchMergeNetworks"].as<bool>(m_searchMergeNetworks);
        m_searchNetworksShown = root["searchNetworksShown"].as<bool>(m_searchNetworksShown);
        m_transfersAllNetworks = root["transfersAllNetworks"].as<bool>(m_transfersAllNetworks);
        m_searchLastMethod = root["searchLastMethod"].as<int>(m_searchLastMethod);
        m_hiddenSearchMethods = readIntList(root, "hiddenSearchMethods");
        m_transferTopView = root["transferTopView"].as<int>(m_transferTopView);
        m_transferBottomView = root["transferBottomView"].as<int>(m_transferBottomView);
        if (auto hist = root["searchHistory"]; hist && hist.IsSequence()) {
            m_searchHistory.clear();
            for (const auto& item : hist)
                m_searchHistory.append(QString::fromStdString(item.as<std::string>()));
        }

        m_toolbarButtonOrder = readIntList(root, "toolbarButtonOrder");

        if (auto colors = root["statsColors"]; colors && colors.IsSequence()) {
            // Read what is there and leave the rest at the factory palette, so a file
            // written by an older build (or a hand-edited short list) still loads.
            const auto count = std::min<size_t>(colors.size(), m_statsColors.size());
            for (size_t i = 0; i < count; ++i)
                m_statsColors[i] = readColor(colors[i], defaultStatsColors()[i]);
        }

        if (auto hdr = root["headers"]; hdr && hdr.IsMap()) {
            for (const auto& pair : hdr) {
                auto key = QString::fromStdString(pair.first.as<std::string>());
                auto val = QByteArray::fromBase64(
                    QByteArray::fromStdString(pair.second.as<std::string>()));
                m_headerStates[key] = val;
            }
        }

        if (auto sv = root["sortValues"]; sv && sv.IsMap()) {
            for (const auto& pair : sv)
                m_sortValues[QString::fromStdString(pair.first.as<std::string>())] =
                    pair.second.as<bool>(false);
        }

        if (auto ste = root["statsTreeExpanded"]; ste && ste.IsSequence()) {
            for (const auto& item : ste)
                m_statsTreeExpanded.insert(QString::fromStdString(item.as<std::string>()));
        }
    } catch (const YAML::Exception& ex) {
        logWarning(QStringLiteral("Failed to parse uistate.yml: %1 — using defaults")
                       .arg(QString::fromStdString(ex.what())));
    }

    importLegacySettings();
}

void UiState::save()
{
    if (!m_configDir.isEmpty())
        save(m_configDir);
}

void UiState::scheduleSave()
{
    if (m_configDir.isEmpty())
        return;   // load() hasn't run — nowhere to write yet

    if (!m_saveTimer) {
        m_saveTimer = std::make_unique<QTimer>();
        m_saveTimer->setSingleShot(true);
        m_saveTimer->setInterval(2000);
        QObject::connect(m_saveTimer.get(), &QTimer::timeout, m_saveTimer.get(),
                         [this] { save(); });
    }
    // start() on a running single-shot timer restarts it, so a burst of resize
    // events (dragging a column edge) collapses into a single write.
    m_saveTimer->start();
}

void UiState::save(const QString& configDir)
{
    if (m_savesHeld)
        return;
    const QString path = configDir + QStringLiteral("/uistate.yml");

    YAML::Emitter out;
    out << YAML::BeginMap;

    writeIntList(out, "serverSplitSizes",     m_serverSplitSizes);
    writeIntList(out, "serverHorzSplitSizes", m_serverHorzSplitSizes);
    writeIntList(out, "kadSplitSizes",        m_kadSplitSizes);
    writeIntList(out, "ed3kKadSplitSizes",    m_ed3kKadSplitSizes);
    writeIntList(out, "transferSplitSizes",   m_transferSplitSizes);
    writeIntList(out, "sharedHorzSplitSizes", m_sharedHorzSplitSizes);
    writeIntList(out, "sharedVertSplitSizes", m_sharedVertSplitSizes);
    writeIntList(out, "messagesSplitSizes",   m_messagesSplitSizes);
    writeIntList(out, "ircSplitSizes",        m_ircSplitSizes);
    writeIntList(out, "statsSplitSizes",      m_statsSplitSizes);
    writeIntList(out, "statsGraphSplitSizes", m_statsGraphSplitSizes);
    writeIntList(out, "torrentSplitSizes",    m_torrentSplitSizes);
    out << YAML::Key << "torrentFilter" << YAML::Value << m_torrentFilter;
    out << YAML::Key << "torrentPaneTab" << YAML::Value << m_torrentPaneTab;
    out << YAML::Key << "kadNetworkTab" << YAML::Value << m_kadNetworkTab;
    out << YAML::Key << "hosterFilter" << YAML::Value << m_hosterFilter;
    out << YAML::Key << "sharedNetworkFilter" << YAML::Value << m_sharedNetworkFilter;

    out << YAML::Key << "windowWidth"      << YAML::Value << m_windowWidth;
    out << YAML::Key << "windowHeight"     << YAML::Value << m_windowHeight;
    if (m_windowPos) {
        out << YAML::Key << "windowX"      << YAML::Value << m_windowPos->x();
        out << YAML::Key << "windowY"      << YAML::Value << m_windowPos->y();
        writeIntList(out, "windowScreens", m_windowScreens);
    }
    out << YAML::Key << "windowMaximized"  << YAML::Value << m_windowMaximized;
    out << YAML::Key << "optionsLastPage"  << YAML::Value << m_optionsLastPage;
    out << YAML::Key << "lastVersionCheck" << YAML::Value << m_lastVersionCheck;
    out << YAML::Key << "lastPeerNotice" << YAML::Value << m_lastPeerNotice;
    out << YAML::Key << "coreNewerNotice" << YAML::Value << m_coreNewerNotice.toStdString();
    out << YAML::Key << "associateNzbFiles" << YAML::Value << m_associateNzbFiles;
    out << YAML::Key << "associateTorrentFiles" << YAML::Value << m_associateTorrentFiles;
    out << YAML::Key << "associateDlcFiles" << YAML::Value << m_associateDlcFiles;
    out << YAML::Key << "clickNLoad" << YAML::Value << m_clickNLoad;
    out << YAML::Key << "clickNLoadPort" << YAML::Value << m_clickNLoadPort;
    out << YAML::Key << "hosterRenewAsk" << YAML::Value << m_hosterRenewAsk;
    if (!m_hosterRenewAsked.isEmpty()) {
        out << YAML::Key << "hosterRenewAsked" << YAML::Value << YAML::BeginMap;
        for (auto it = m_hosterRenewAsked.cbegin(); it != m_hosterRenewAsked.cend(); ++it)
            out << YAML::Key << it.key().toStdString() << YAML::Value << static_cast<int64_t>(it.value());
        out << YAML::EndMap;
    }
    if (m_associateEd2kLinks)
        out << YAML::Key << "associateEd2kLinks" << YAML::Value << *m_associateEd2kLinks;
    if (m_appliedFileTypes)
        out << YAML::Key << "appliedFileTypes" << YAML::Value << *m_appliedFileTypes;
    out << YAML::Key << "portableMode" << YAML::Value << m_portableMode;
    if (!m_replacedAssociations.isEmpty()) {
        out << YAML::Key << "replacedAssociations" << YAML::Value << YAML::BeginMap;
        for (auto it = m_replacedAssociations.cbegin(); it != m_replacedAssociations.cend(); ++it)
            out << YAML::Key << YAML::DoubleQuoted << it.key().toStdString()
                << YAML::Value << YAML::DoubleQuoted << it.value().toStdString();
        out << YAML::EndMap;
    }
    if (m_menuEntry)
        out << YAML::Key << "menuEntry" << YAML::Value << *m_menuEntry;
    out << YAML::Key << "addLinksWithoutConfirm" << YAML::Value << m_addLinksWithoutConfirm;
    out << YAML::Key << "knownLinkPopup" << YAML::Value << m_knownLinkPopup;
    out << YAML::Key << "miniMuleAutoClose" << YAML::Value << m_miniMuleAutoClose;
    out << YAML::Key << "firstStartWizardDone" << YAML::Value << m_firstStartWizardDone;
    if (!m_remoteCore.host.isEmpty()) {
        out << YAML::Key << "remoteCore" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "host" << YAML::Value << m_remoteCore.host.toStdString();
        out << YAML::Key << "port" << YAML::Value << static_cast<int>(m_remoteCore.port);
        // quoted: an all-digit token stays text
        out << YAML::Key << "token" << YAML::Value << YAML::DoubleQuoted << m_remoteCore.token.toStdString();
        out << YAML::EndMap;
    }
    if (m_language)
        out << YAML::Key << "language" << YAML::Value << m_language->toStdString();
    out << YAML::Key << "dateFormat" << YAML::Value << m_dateFormat;
    out << YAML::Key << "startCount" << YAML::Value << m_startCount;
    out << YAML::Key << "lowIdHintDisabled" << YAML::Value << lowIdHintDisabled();
    if (m_lowIdHintResets > 0)
        out << YAML::Key << "lowIdHintResets" << YAML::Value << m_lowIdHintResets;
    for (size_t i = 0; i < m_seenPorts.size(); ++i) {
        const SeenPorts& seen = m_seenPorts[i];
        if (seen == SeenPorts{})
            continue;
        out << YAML::Key << kSeenPortsKeys[i] << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "core" << YAML::Value << YAML::DoubleQuoted << seen.core.toStdString();
        out << YAML::Key << "tcp" << YAML::Value << seen.tcp;
        out << YAML::Key << "udp" << YAML::Value << seen.udp;
        out << YAML::Key << "open" << YAML::Value << seen.open;
        out << YAML::Key << "moved" << YAML::Value << seen.moved;
        out << YAML::EndMap;
    }
    out << YAML::Key << "showCountryFlags" << YAML::Value << m_showCountryFlags;
    out << YAML::Key << "systemFileIcons" << YAML::Value << m_systemFileIcons;
    out << YAML::Key << "showTaskbarProgress" << YAML::Value << m_showTaskbarProgress;
    out << YAML::Key << "mainAlwaysOnTop" << YAML::Value << m_mainAlwaysOnTop;
    out << YAML::Key << "showDownloadStatusFilter" << YAML::Value << m_showDownloadStatusFilter;
    out << YAML::Key << "downloadSortHistory" << YAML::Value << m_downloadSortHistory;
    {
        QList<int> keys;
        for (const auto& [column, order] : m_downloadSortHistoryKeys)
            keys.append(order == Qt::DescendingOrder ? -(column + 1) : column + 1);
        writeIntList(out, "downloadSortHistoryKeys", keys);
    }
    out << YAML::Key << "showTorrentStatusFilter" << YAML::Value << m_showTorrentStatusFilter;
    out << YAML::Key << "showHosterStatusFilter" << YAML::Value << m_showHosterStatusFilter;
    out << YAML::Key << "showHosterProxyCache" << YAML::Value << m_showHosterProxyCache;
    out << YAML::Key << "hosterAddPaused" << YAML::Value << m_hosterAddPaused;
    out << YAML::Key << "grabberAddPaused" << YAML::Value << m_grabberAddPaused;
    out << YAML::Key << "hosterAddDir" << YAML::Value << m_hosterAddDir.toStdString();
    out << YAML::Key << "grabberAddDir" << YAML::Value << m_grabberAddDir.toStdString();
    out << YAML::Key << "grabberExpandMaxLinks" << YAML::Value << m_grabberExpandMaxLinks;
    out << YAML::Key << "downloadStatusFilter" << YAML::Value << m_downloadStatusFilter;
    writeIntList(out, "transferNetworkFilters", m_transferNetworkFilters);
    out << YAML::Key << "kadAutoShowLookups" << YAML::Value << m_kadAutoShowLookups;
    out << YAML::Key << "kadListAutoScroll" << YAML::Value << m_kadListAutoScroll;
    out << YAML::Key << "closedSidebars" << YAML::Value << YAML::BeginSeq;
    for (const QString& window : m_closedSidebars)
        out << window.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "toolbarButtonStyle" << YAML::Value << m_toolbarButtonStyle;
    out << YAML::Key << "colorScheme" << YAML::Value << m_colorScheme;
    out << YAML::Key << "fontScalePercent" << YAML::Value << m_fontScalePercent;
    out << YAML::Key << "speedGraphBackground" << YAML::Value << m_speedGraphBackground;

    if (!m_toolbarSkinPath.isEmpty())
        out << YAML::Key << "toolbarSkinPath" << YAML::Value << m_toolbarSkinPath.toStdString();
    if (!m_skinProfilePath.isEmpty())
        out << YAML::Key << "skinProfilePath" << YAML::Value << m_skinProfilePath.toStdString();
    out << YAML::Key << "searchShowUsenet" << YAML::Value << m_searchShowUsenet;
    out << YAML::Key << "searchShowKad" << YAML::Value << m_searchShowKad;
    out << YAML::Key << "searchShowTorrent" << YAML::Value << m_searchShowTorrent;
    out << YAML::Key << "searchShowWeb" << YAML::Value << m_searchShowWeb;
    out << YAML::Key << "searchHideRelatedContent" << YAML::Value << m_searchHideRelatedContent;
    out << YAML::Key << "searchCompleteOnly" << YAML::Value << m_searchCompleteOnly;
    out << YAML::Key << "searchMergeNetworks" << YAML::Value << m_searchMergeNetworks;
    out << YAML::Key << "searchNetworksShown" << YAML::Value << m_searchNetworksShown;
    out << YAML::Key << "transfersAllNetworks" << YAML::Value << m_transfersAllNetworks;
    if (m_searchLastMethod >= 0)
        out << YAML::Key << "searchLastMethod" << YAML::Value << m_searchLastMethod;
    if (!m_hiddenSearchMethods.isEmpty())
        writeIntList(out, "hiddenSearchMethods", m_hiddenSearchMethods);
    if (m_transferTopView >= 0)
        out << YAML::Key << "transferTopView" << YAML::Value << m_transferTopView;
    if (m_transferBottomView >= 0)
        out << YAML::Key << "transferBottomView" << YAML::Value << m_transferBottomView;
    if (!m_searchHistory.isEmpty()) {
        out << YAML::Key << "searchHistory" << YAML::Value << YAML::BeginSeq;
        for (const QString& s : m_searchHistory)
            out << s.toStdString();
        out << YAML::EndSeq;
    }

    if (!m_toolbarButtonOrder.isEmpty())
        writeIntList(out, "toolbarButtonOrder", m_toolbarButtonOrder);

    // Only once the user has moved away from MFC's palette — an untouched install
    // keeps its uistate.yml free of fifteen lines that say nothing.
    if (m_statsColors != defaultStatsColors()) {
        out << YAML::Key << "statsColors" << YAML::Value << YAML::Flow << YAML::BeginSeq;
        for (const QColor& c : m_statsColors)
            out << (c.isValid() ? c.name(QColor::HexRgb).toStdString() : kAutoColor);
        out << YAML::EndSeq;
    }

    if (!m_headerStates.isEmpty()) {
        out << YAML::Key << "headers" << YAML::Value << YAML::BeginMap;
        for (auto it = m_headerStates.cbegin(); it != m_headerStates.cend(); ++it)
            out << YAML::Key << it.key().toStdString()
                << YAML::Value << it.value().toBase64().toStdString();
        out << YAML::EndMap;
    }

    if (!m_dialogSizes.isEmpty()) {
        out << YAML::Key << "dialogSizes" << YAML::Value << YAML::BeginMap;
        for (auto it = m_dialogSizes.cbegin(); it != m_dialogSizes.cend(); ++it)
            out << YAML::Key << it.key().toStdString() << YAML::Value << YAML::Flow
                << YAML::BeginSeq << it.value().width() << it.value().height() << YAML::EndSeq;
        out << YAML::EndMap;
    }

    if (!m_dialogFolders.isEmpty()) {
        out << YAML::Key << "dialogFolders" << YAML::Value << YAML::BeginMap;
        for (auto it = m_dialogFolders.cbegin(); it != m_dialogFolders.cend(); ++it)
            out << YAML::Key << it.key().toStdString() << YAML::Value << it.value().toStdString();
        out << YAML::EndMap;
    }

    if (!m_torrentCreator.isEmpty()) {
        out << YAML::Key << "torrentCreator" << YAML::Value << YAML::BeginMap;
        for (auto it = m_torrentCreator.cbegin(); it != m_torrentCreator.cend(); ++it)
            out << YAML::Key << it.key().toStdString() << YAML::Value << it.value().toStdString();
        out << YAML::EndMap;
    }

    if (!m_roomReadUpTo.isEmpty()) {
        out << YAML::Key << "roomReadUpTo" << YAML::Value << YAML::BeginMap;
        for (auto it = m_roomReadUpTo.cbegin(); it != m_roomReadUpTo.cend(); ++it)
            out << YAML::Key << it.key().toStdString() << YAML::Value << static_cast<int64_t>(it.value());
        out << YAML::EndMap;
    }

    if (!m_closedRoomTabs.isEmpty()) {
        out << YAML::Key << "closedRoomTabs" << YAML::Value << YAML::BeginSeq;
        for (const QString& room : m_closedRoomTabs)
            out << room.toStdString();
        out << YAML::EndSeq;
    }

    if (!m_recentSmileys.isEmpty()) {
        out << YAML::Key << "recentSmileys" << YAML::Value << YAML::BeginSeq;
        for (const QString& code : m_recentSmileys)
            out << code.toStdString();
        out << YAML::EndSeq;
    }
    if (!m_mutedRooms.isEmpty()) {
        out << YAML::Key << "mutedRooms" << YAML::Value << YAML::BeginSeq;
        for (const QString& room : m_mutedRooms)
            out << room.toStdString();
        out << YAML::EndSeq;
    }
    if (!m_mutedIrcChannels.isEmpty()) {
        out << YAML::Key << "mutedIrcChannels" << YAML::Value << YAML::BeginSeq;
        for (const QString& key : m_mutedIrcChannels)
            out << key.toStdString();
        out << YAML::EndSeq;
    }

    if (!m_sortValues.isEmpty()) {
        out << YAML::Key << "sortValues" << YAML::Value << YAML::BeginMap;
        for (auto it = m_sortValues.cbegin(); it != m_sortValues.cend(); ++it)
            out << YAML::Key << it.key().toStdString() << YAML::Value << it.value();
        out << YAML::EndMap;
    }

    if (!m_statsTreeExpanded.isEmpty()) {
        out << YAML::Key << "statsTreeExpanded" << YAML::Value << YAML::BeginSeq;
        QList<QString> sorted(m_statsTreeExpanded.cbegin(), m_statsTreeExpanded.cend());
        sorted.sort();
        for (const auto& s : sorted)
            out << s.toStdString();
        out << YAML::EndSeq;
    }

    out << YAML::EndMap;

    // off the GUI thread: a commit waits for the disk (report 43); the writer logs a failure
    QByteArray bytes(out.c_str(), static_cast<qsizetype>(out.size()));
    bytes.append('\n');
    // Holds the remote core's token: only the user reads it, as preferences.yml
    BackgroundFileWriter::WriteFn writeFn;
    if (!m_remoteCore.token.isEmpty())
        writeFn = [](const QString& file, const QByteArray& data) {
            if (!BackgroundFileWriter::saveFile(file, data))
                return false;
            if (QString error; !makeOwnerOnly(file, &error))
                logWarning(QStringLiteral("uistate.yml: %1").arg(error));
            return true;
        };
    if (lowIdHintDisabled()) {
        BackgroundFileWriter::instance().write(path, std::move(bytes), std::move(writeFn));
        return;
    }
    // Another GUI window on this config may have ticked "Don't show this again" (#146): the
    // file is looked at by the writer. was: read here, behind a write of it in progress
    BackgroundFileWriter::instance().writeProduced(
        path,
        [path, bytes = std::move(bytes), offOnDisk = m_lowIdHintOffOnDisk, resets = m_lowIdHintResets] {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly))
                return bytes;
            const QByteArray onDisk = file.readAll();
            // a tick from before the last reset is undone, not another window's
            const bool sameRound = resets == 0
                ? !onDisk.contains("lowIdHintResets: ")
                : onDisk.contains(QByteArray("lowIdHintResets: " + QByteArray::number(resets) + '\n'));
            if (!sameRound || !onDisk.contains("lowIdHintDisabled: true"))
                return bytes;
            *offOnDisk = true;
            QByteArray kept = bytes;
            kept.replace("lowIdHintDisabled: false", "lowIdHintDisabled: true");
            return kept;
        },
        std::move(writeFn));
}

// ---------------------------------------------------------------------------
// Ports seen, for the Low ID hint
// ---------------------------------------------------------------------------

bool UiState::notePorts(PortNetwork network, const QString& core, int tcp, int udp, bool open)
{
    if (tcp == 0 && udp == 0)
        return false;   // closed or not reported
    SeenPorts& seen = m_seenPorts[size_t(network)];
    const SeenPorts before = seen;
    // 0 = not open (yet): no change of port
    const auto differs = [](int was, int now) { return was != 0 && now != 0 && was != now; };
    const bool changed = seen.core == core && (differs(seen.tcp, tcp) || differs(seen.udp, udp));
    if (seen.core != core)
        seen = {.core = core};   // another core's ports say nothing about these
    const bool reset = changed && seen.open;
    if (changed) {
        seen.moved = seen.moved || seen.open;
        seen.open = false;
    }
    if (tcp != 0)
        seen.tcp = tcp;
    if (udp != 0)
        seen.udp = udp;
    if (open) {
        seen.open = true;
        seen.moved = false;
    }
    if (reset && lowIdHintDisabled()) {
        m_lowIdHintDisabled = false;
        // a new one: a write still in progress may set the old one
        m_lowIdHintOffOnDisk = std::make_shared<std::atomic_bool>(false);
        ++m_lowIdHintResets;
    }
    if (reset)
        save();
    else if (seen != before)
        scheduleSave();
    return reset;
}

// ---------------------------------------------------------------------------
// Statistics colours
// ---------------------------------------------------------------------------

const std::array<QColor, UiState::kStatsColorCount>& UiState::defaultStatsColors()
{
    // MFC's defcol table, same order (srchybrid/Preferences.cpp:1817-1821), except slot 7
    // for 3:1 contrast (issue #18). Slot 11
    // is the tray meter bar: MFC stores black there and overwrites it at startup from
    // the taskbar's brightness, so an invalid colour is the honest default for us.
    static const std::array<QColor, kStatsColorCount> defaults = {{
        QColor(0, 0, 64),        //  0 Background
        QColor(192, 192, 255),   //  1 Grid
        QColor(128, 255, 128),   //  2 Download current
        QColor(0, 210, 0),       //  3 Download average
        QColor(0, 128, 0),       //  4 Download session average
        QColor(255, 128, 128),   //  5 Upload current
        QColor(200, 0, 0),       //  6 Upload average
        QColor(255, 64, 0),      //  7 Upload session average — MFC 140,0,0 is 2:1 on the background
        QColor(150, 150, 255),   //  8 Active connections
        QColor(192, 0, 192),     //  9 Total uploads (queue length)
        QColor(255, 255, 128),   // 10 Active uploads
        QColor(),                // 11 Tray meter bar — follows the system theme
        QColor(255, 255, 255),   // 12 Active downloads
        QColor(255, 255, 255),   // 13 Upload friend slots
        QColor(255, 190, 190),   // 14 Upload current (excl. overhead)
        QColor(0, 200, 255),     // 15 Download Usenet — not in MFC
        QColor(255, 170, 0),     // 16 Download BitTorrent — not in MFC
        QColor(255, 215, 0),     // 17 Upload BitTorrent — not in MFC
        QColor(190, 120, 255),   // 18 Download ed3k — not in MFC
        QColor(255, 120, 220),   // 19 Upload ed3k — not in MFC
        QColor(255, 100, 100),   // 20 Download Hoster — not in MFC (no red in that graph)
        QColor(255, 240, 120),   // 21 Download Hoster proxy (for others) — not in MFC
        QColor(0, 220, 200),     // 22 Upload Hoster proxy (to buyers) — not in MFC (no cyan there)
    }};
    return defaults;
}

QColor UiState::statsColor(int index) const
{
    if (index < 0 || index >= kStatsColorCount)
        return {};
    return m_statsColors[static_cast<size_t>(index)];
}

void UiState::setStatsColors(const std::array<QColor, kStatsColorCount>& colors)
{
    if (m_statsColors == colors)
        return;
    m_statsColors = colors;
    scheduleSave();
}

// ---------------------------------------------------------------------------
// Splitter bindings
// ---------------------------------------------------------------------------

void UiState::bindServerSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_serverSplitSizes);
}

void UiState::bindServerHorzSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_serverHorzSplitSizes);
}

void UiState::bindKadSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_kadSplitSizes);
}

void UiState::bindEd3kKadSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_ed3kKadSplitSizes);
}

void UiState::bindTransferSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_transferSplitSizes);
}

void UiState::bindSharedHorzSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_sharedHorzSplitSizes);
}

void UiState::bindSharedVertSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_sharedVertSplitSizes);
}

bool UiState::bindMessagesSplitter(QSplitter* splitter)
{
    return bindSplitter(splitter, m_messagesSplitSizes);
}

void UiState::bindIrcSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_ircSplitSizes);
}

void UiState::bindStatsSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_statsSplitSizes);
}

void UiState::bindTorrentSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_torrentSplitSizes);
}

void UiState::bindStatsGraphSplitter(QSplitter* splitter)
{
    bindSplitter(splitter, m_statsGraphSplitSizes);
}

// ---------------------------------------------------------------------------
// Stats tree expansion state
// ---------------------------------------------------------------------------

/// Deepest level whose expansion is remembered (0 = top-level).
static constexpr int kStatsTreeMaxDepth = 2;

/// Path key for a tree item (e.g. "Transfer/Uploads/Session"). A row that carries a
/// value ("Found Sources: 12") is keyed by its label only, or the key would change
/// with every update.
static QString itemPath(QTreeWidgetItem* item)
{
    QStringList parts;
    for (auto* cur = item; cur; cur = cur->parent())
        parts.prepend(cur->text(0).section(QLatin1Char(':'), 0, 0).trimmed());
    return parts.join(QLatin1Char('/'));
}

/// Depth of a tree item (0 = top-level).
static int itemDepth(QTreeWidgetItem* item)
{
    int d = 0;
    for (auto* cur = item->parent(); cur; cur = cur->parent())
        ++d;
    return d;
}

static void restoreStatsExpansion(QTreeWidgetItem* parent, int depth, const QSet<QString>& expanded)
{
    for (int i = 0; i < parent->childCount(); ++i) {
        auto* item = parent->child(i);
        item->setExpanded(expanded.contains(itemPath(item)));
        if (depth < kStatsTreeMaxDepth)
            restoreStatsExpansion(item, depth + 1, expanded);
    }
}

void UiState::bindStatsTree(QTreeWidget* tree, std::function<bool()> paused)
{
    // Apply defaults on first run
    if (m_statsTreeExpanded.isEmpty()) {
        m_statsTreeExpanded = {
            QStringLiteral("Transfer"),
            QStringLiteral("Connection"),
            QStringLiteral("Time Statistics")
        };
    }

    restoreStatsExpansion(tree->invisibleRootItem(), 0, m_statsTreeExpanded);

    // Auto-capture on expand/collapse
    QObject::connect(tree, &QTreeWidget::itemExpanded, tree, [this, paused](QTreeWidgetItem* item) {
        if (!(paused && paused()) && itemDepth(item) <= kStatsTreeMaxDepth) {
            m_statsTreeExpanded.insert(itemPath(item));
            scheduleSave();
        }
    });
    QObject::connect(tree, &QTreeWidget::itemCollapsed, tree, [this, paused](QTreeWidgetItem* item) {
        if (!(paused && paused()) && itemDepth(item) <= kStatsTreeMaxDepth) {
            m_statsTreeExpanded.remove(itemPath(item));
            scheduleSave();
        }
    });
}

// ---------------------------------------------------------------------------
// Window / header bindings
// ---------------------------------------------------------------------------

void UiState::bindMainWindow(QMainWindow* window)
{
    if (m_windowWidth > 0 && m_windowHeight > 0)
        window->resize(m_windowWidth, m_windowHeight);

    if (!m_windowPos || !canPlaceWindows())
        return;
    QList<QRect> screens;
    for (const QScreen* screen : QGuiApplication::screens())
        screens.append(screen->availableGeometry());
    const int titleBar = window->style()->pixelMetric(QStyle::PM_TitleBarHeight, nullptr, window);
    // setGeometry, not move(): the frame size is unknown before the first show
    const QRect saved(*m_windowPos, window->size());
    const QList<int> layout = screenLayout();
    const auto rect = restoredWindowRect(saved, m_windowScreens, layout, screens, titleBar);
    if (!rect)
        return;
    window->setGeometry(*rect);
    if (*rect == saved && m_windowScreens == layout
        && QGuiApplication::platformName() == QLatin1String("xcb"))
        m_placement = new PlacementRestorer(window, saved, layout);
}

void UiState::captureMainWindow(QMainWindow* window)
{
    m_windowMaximized = window->isMaximized();
    const bool normal = !m_windowMaximized && !window->isFullScreen();
    if (normal) {
        m_windowWidth  = window->width();
        m_windowHeight = window->height();
    }
    // When maximized, keep the last saved normal size so it restores correctly.

    // Never shown (started in the tray or minimized): not placed yet, keep what was saved
    if (!canPlaceWindows() || window->testAttribute(Qt::WA_PendingMoveEvent)
        || m_placement)
        return;
    if (normal) {
        m_windowPos = window->geometry().topLeft();
        m_windowScreens = screenLayout();
        return;
    }
    // Maximized: the normal rect must be on this screen, or it reopens on another one
    const QScreen* screen = window->screen();
    if (!screen)
        return;
    const QRect avail = screen->availableGeometry();
    if (const QRect rect = window->normalGeometry(); rect.isValid() && avail.contains(rect.center())) {
        m_windowPos = rect.topLeft();
    } else if (const QSize size(m_windowWidth, m_windowHeight);
               !m_windowPos || !avail.contains(QRect(*m_windowPos, size).center())) {
        QRect centred({}, size.isEmpty() ? window->minimumSizeHint() : size);
        centred.moveCenter(avail.center());
        m_windowPos = centred.topLeft();
    }
    m_windowScreens = screenLayout();
}

std::optional<QRect> UiState::restoredWindowRect(const QRect& saved, const QList<int>& savedLayout,
                                                 const QList<int>& layout, const QList<QRect>& screens,
                                                 int titleBarHeight)
{
    const QRect frame = saved.adjusted(0, -titleBarHeight, 0, 0);
    if (!savedLayout.isEmpty() && savedLayout == layout
        && std::ranges::any_of(screens, [&](const QRect& screen) { return screen.intersects(frame); }))
        return saved;
    return reachableWindowRect(saved, screens, titleBarHeight);
}

QList<int> UiState::screenLayout()
{
    QList<QRect> rects;
    for (const QScreen* screen : QGuiApplication::screens())
        rects.append(screen->geometry());
    std::ranges::sort(rects, {}, [](const QRect& r) {
        return std::tuple(r.x(), r.y(), r.width(), r.height());
    });
    QList<int> layout;
    for (const QRect& r : rects)
        layout << r.x() << r.y() << r.width() << r.height();
    return layout;
}

std::optional<QRect> UiState::reachableWindowRect(const QRect& saved, const QList<QRect>& screens,
                                                  int titleBarHeight)
{
    constexpr int kGrabWidth = 100;   // title bar left on screen to drag the window by
    const QRect titleBar(saved.x(), saved.y() - titleBarHeight, saved.width(), titleBarHeight);

    const QRect* best = nullptr;
    qint64 bestArea = 0;
    for (const QRect& screen : screens) {
        const QRect grab = titleBar & screen;
        if (grab.height() >= titleBarHeight / 2 && grab.width() >= std::min(kGrabWidth, saved.width()))
            return saved;
        const QRect part = saved & screen;
        const qint64 area = part.isEmpty() ? 0 : qint64{part.width()} * part.height();
        if (area > bestArea) {
            bestArea = area;
            best = &screen;
        }
    }
    if (!best)
        return std::nullopt;

    // Top left last: the title bar wins when the window is larger than the screen
    QRect rect = saved;
    const int top = best->top() + titleBarHeight;
    rect.moveLeft(std::max(best->left(), std::min(rect.left(), best->right() + 1 - rect.width())));
    rect.moveTop(std::max(top, std::min(rect.top(), best->bottom() + 1 - rect.height())));
    return rect;
}

void UiState::setDialogSize(const QString& key, QSize size)
{
    // An invalid size clears it -- back to the designed default.
    if (!size.isValid() || size.isEmpty()) {
        if (m_dialogSizes.remove(key) > 0)
            scheduleSave();
        return;
    }
    if (m_dialogSizes.value(key) == size)
        return;

    m_dialogSizes[key] = size;
    scheduleSave();   // the dialog closes long before the main window does
}

void UiState::setDialogFolder(const QString& key, const QString& dir)
{
    if (dir.isEmpty() || m_dialogFolders.value(key) == dir)
        return;
    m_dialogFolders[key] = dir;
    scheduleSave();
}

void UiState::bindHeaderView(QHeaderView* header, const QString& key)
{
    // Restore saved state (overrides hardcoded defaults if available)
    if (auto it = m_headerStates.constFind(key); it != m_headerStates.constEnd() && !it->isEmpty())
        restoreHeaderState(header, *it);

    // Cache current state and auto-update on any change.
    // A header with no sections (model not attached yet, or just swapped to
    // nullptr) serialises to an empty state that restoreState() later rejects on
    // a column count mismatch — caching it would silently destroy the saved layout.
    auto capture = [this, header, key]() { captureHeaderState(header, key); };
    capture();

    QObject::connect(header, &QHeaderView::sectionResized, header, capture);
    QObject::connect(header, &QHeaderView::sectionMoved,   header, capture);
    QObject::connect(header, &QHeaderView::sortIndicatorChanged, header, capture);

    // A header view's parent is its owning item view; guard its selection so a
    // model reset can't leave a stale index for a deferred header repaint to crash on.
    if (auto* view = qobject_cast<QAbstractItemView*>(header->parentWidget()))
        guardSelectionOnReset(view);
}

void UiState::applyHeaderState(QHeaderView* header, const QString& key)
{
    if (auto it = m_headerStates.constFind(key); it != m_headerStates.constEnd() && !it->isEmpty())
        restoreHeaderState(header, *it);
}

int UiState::headerStateSectionCount(const QString& key) const
{
    const QByteArray state = m_headerStates.value(key);
    if (state.isEmpty())
        return -1;

    // QHeaderView::saveState() layout: marker, version, then QHeaderViewPrivate::write()
    QDataStream in(state);
    in.setVersion(QDataStream::Qt_5_0);
    int marker = 0, version = 0, orientation = 0, sortOrder = 0, sortSection = 0;
    bool sortShown = false;
    QList<int> visualIndices, logicalIndices;
    QBitArray hidden;
    QHash<int, int> hiddenSizes;
    int length = 0, sectionCount = -1;
    in >> marker >> version >> orientation >> sortOrder >> sortSection >> sortShown
       >> visualIndices >> logicalIndices >> hidden >> hiddenSizes >> length >> sectionCount;
    return in.status() == QDataStream::Ok && marker == 0xff ? sectionCount : -1;
}

bool UiState::restoreHeaderState(QHeaderView* header, const QByteArray& state)
{
    // Also repairs a state an earlier build saved after hitting the Qt bug
    if (!header->restoreState(repairedHeaderState(state)))
        return false;

    // Sections appended past the saved count: re-apply with the length fixed.
    // Counts now match, so Qt takes no append path the second time.
    const QByteArray current = header->saveState();
    if (const QByteArray fixed = repairedHeaderState(current); fixed != current)
        header->restoreState(fixed);
    return true;
}

void UiState::captureHeaderState(QHeaderView* header, const QString& key)
{
    if (header->count() == 0)
        return;
    m_headerStates[key] = header->saveState();
    scheduleSave();
}

void UiState::guardSelectionOnReset(QAbstractItemView* view)
{
    if (!view)
        return;
    auto* model = view->model();
    if (!model)
        return;

    // Clear selection the moment a (source) reset begins, before the proxy's
    // persistent-index mapping is torn down — prevents a deferred header paint
    // from dereferencing a stale index in QSortFilterProxyModel::parent().
    // Resolve selectionModel() lazily (a later setModel() swaps it); bind the
    // connection lifetime to the view.
    QObject::connect(model, &QAbstractItemModel::modelAboutToBeReset, view, [view] {
        if (auto* sel = view->selectionModel()) {
            sel->clearCurrentIndex();   // currentIndex also holds a persistent index
            sel->clearSelection();
        }
    });
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

QByteArray UiState::repairedHeaderState(const QByteArray& state)
{
    // Layout per QHeaderView::saveState() / QHeaderViewPrivate::write() (Qt 6.10)
    QDataStream in(state);
    in.setVersion(QDataStream::Qt_5_0);
    int marker = 0, version = 0, orientation = 0, sortOrder = 0, sortSection = 0;
    bool sortShown = false;
    QList<int> visualIndices, logicalIndices;
    QBitArray hidden;
    QHash<int, int> hiddenSizes;
    in >> marker >> version >> orientation >> sortOrder >> sortSection >> sortShown
       >> visualIndices >> logicalIndices >> hidden >> hiddenSizes;
    if (in.status() != QDataStream::Ok || marker != 0xff || version != 0)
        return state;

    const qint64 lengthPos = in.device()->pos();
    int length = 0, sectionCount = 0, stretch = 0, contents = 0, defaultSize = 0,
        minimumSize = 0, align = 0, resizeMode = 0;
    bool movable = false, clickable = false, highlight = false, stretchLast = false,
         cascading = false;
    quint32 itemCount = 0;
    in >> length >> sectionCount >> movable >> clickable >> highlight >> stretchLast
       >> cascading >> stretch >> contents >> defaultSize >> minimumSize >> align
       >> resizeMode >> itemCount;
    if (in.status() != QDataStream::Ok || itemCount == 0)
        return state;

    // SectionItem: size, span count (Qt 4 spans), resize mode
    qint64 total = 0;
    for (quint32 i = 0; i < itemCount; ++i) {
        int size = 0, span = 0, mode = 0;
        in >> size >> span >> mode;
        if (in.status() != QDataStream::Ok)
            return state;
        total += span > 1 ? qint64(size / span) * span : qint64(size) * std::max(span, 0);
    }
    if (total == length || total > std::numeric_limits<int>::max())
        return state;

    QByteArray fixed = state;
    QDataStream out(&fixed, QIODevice::ReadWrite);
    out.setVersion(QDataStream::Qt_5_0);
    out.device()->seek(lengthPos);
    out << static_cast<int>(total);
    return fixed;
}

bool UiState::bindSplitter(QSplitter* splitter, QList<int>& sizes)
{
    // Only restore a size list that matches the pane count — a mismatch means the
    // splitter was saved by a different layout, and QSplitter would silently
    // ignore the extra/missing entries.
    const bool restored = !sizes.isEmpty() && sizes.size() == splitter->count();
    if (restored)
        splitter->setSizes(sizes);

    QObject::connect(splitter, &QSplitter::splitterMoved, splitter,
                     [this, splitter, &sizes]() {
        sizes = splitter->sizes();
        scheduleSave();
    });
    return restored;
}

void UiState::importLegacySettings()
{
    // Default-constructed QSettings = the platform store, keyed by org/app name.
    // Reading a store that does not exist creates nothing.
#ifdef Q_OS_LINUX
    // Linux app name was "GUI" up to v0.6.22. Native = INI here (~/.config/eMule/GUI.conf);
    // say IniFormat so QSettings::setPath() redirects it too
    QSettings legacy(QSettings::IniFormat, QSettings::UserScope,
                     QCoreApplication::organizationName(), QStringLiteral("GUI"));
#else
    QSettings legacy;
#endif
    legacy.setFallbacksEnabled(false);   // macOS would add global system keys
    const QStringList keys = legacy.allKeys();
    if (keys.isEmpty())
        return;

    // uistate.yml wins when it already holds a value
    if (m_searchLastMethod < 0)
        m_searchLastMethod = legacy.value(QStringLiteral("search/lastMethodType"), -1).toInt();
    if (m_searchHistory.isEmpty())
        m_searchHistory = legacy.value(QStringLiteral("search/history")).toStringList();
    if (m_transferTopView < 0)
        m_transferTopView = legacy.value(QStringLiteral("transfer/topView"), -1).toInt();
    if (m_transferBottomView < 0)
        m_transferBottomView = legacy.value(QStringLiteral("transfer/bottomView"), -1).toInt();

    legacy.clear();
    legacy.sync();
#ifdef Q_OS_LINUX
    // INI file ~/.config/eMule/GUI.conf: drop it, and its folder when empty.
    // macOS plist / Windows registry are left to clear().
    const QFileInfo file(legacy.fileName());
    QFile::remove(file.absoluteFilePath());
    QDir().rmdir(file.absolutePath());
#endif
    logInfo(QStringLiteral("Moved %1 GUI setting(s) from %2 to uistate.yml")
                .arg(keys.size()).arg(legacy.fileName()));
    save();
}

} // namespace eMule
