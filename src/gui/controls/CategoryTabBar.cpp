#include "pch.h"
/// @file CategoryTabBar.cpp
/// @brief The category tab strip — implementation.

#include "controls/CategoryTabBar.h"

#include "app/IpcClient.h"
#include "controls/CategoryFilterProxy.h"
#include "prefs/Preferences.h"
#include "utils/MenuUtils.h"
#include "utils/StatusBarNotifier.h"
#include "dialogs/CategoryDialog.h"
#include "utils/PreviewLauncher.h"
#include "utils/TooltipDelayStyle.h"

#include <algorithm>

#include <QCborArray>
#include <QCborMap>
#include <QColor>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QTimer>
#include <QActionGroup>
#include <QMenu>
#include <QMessageBox>
#include <QApplication>
#include <QPainter>
#include <QPointer>
#include <QSignalBlocker>
#include <QStyleOptionTab>
#include <QToolButton>

namespace eMule {

using namespace Ipc;

namespace {

/// Draws the selected tab's label in bold while "Show active downloads in bold" is
/// on, and makes that tab wide enough for it. Wraps the app style like the list headers.
class BoldCurrentTabStyle : public TooltipDelayStyle {
public:
    // App base style, not the desktop one: Win10 dark Fusion fallback (report #42)
    explicit BoldCurrentTabStyle(QObject* parent)
        : TooltipDelayStyle(createAppBaseStyle())
    {
        setParent(parent);
    }

    void drawControl(ControlElement element, const QStyleOption* option, QPainter* painter,
                     const QWidget* widget) const override
    {
        if (element == CE_TabBarTabLabel && boldTab(option)) {
            painter->save();
            QFont font = painter->font();
            font.setBold(true);
            painter->setFont(font);
            TooltipDelayStyle::drawControl(element, option, painter, widget);
            painter->restore();
            return;
        }
        TooltipDelayStyle::drawControl(element, option, painter, widget);
    }

    QSize sizeFromContents(ContentsType type, const QStyleOption* option, const QSize& size,
                           const QWidget* widget) const override
    {
        QSize result = TooltipDelayStyle::sizeFromContents(type, option, size, widget);
        if (type == CT_TabBarTab && widget && boldTab(option)) {
            const auto* tab = static_cast<const QStyleOptionTab*>(option);
            QFont bold = widget->font();
            bold.setBold(true);
            const int extra = QFontMetrics(bold).horizontalAdvance(tab->text)
                            - widget->fontMetrics().horizontalAdvance(tab->text);
            if (extra > 0)
                result.rwidth() += extra;
        }
        return result;
    }

private:
    [[nodiscard]] static bool boldTab(const QStyleOption* option)
    {
        return thePrefs.showActiveDownloadsBold() && (option->state & State_Selected)
            && qstyleoption_cast<const QStyleOptionTab*>(option);
    }
};

/// Ids of a row drag
QStringList idsOf(const QMimeData* mime)
{
    return QString::fromUtf8(mime->data(QLatin1String(CategoryTabBar::kDownloadsMime)))
        .split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

} // namespace

CategoryTabBar::CategoryTabBar(QWidget* parent) : QTabBar(parent)
{
    setExpanding(false);
    setDocumentMode(true);
    setStyle(new BoldCurrentTabStyle(this));
    addTab(tr("All"));
    setTabData(0, QVariant::fromValue(int64_t{0}));

    m_listButton = new QToolButton(this);   // the panel's layout takes it over
    m_listButton->setObjectName(QStringLiteral("categoryListButton"));
    m_listButton->setAutoRaise(true);
    m_listButton->setPopupMode(QToolButton::InstantPopup);
    m_listButton->setIcon(menuIcon("Category.ico"));
    m_listMenu = new QMenu(m_listButton);
    m_listButton->setMenu(m_listMenu);
    m_listButton->hide();
    m_listButton->setAcceptDrops(true);   // rows for a category without a tab
    m_listButton->installEventFilter(this);
    connect(m_listMenu, &QMenu::aboutToShow, this, &CategoryTabBar::fillListMenu);

    connect(this, &QTabBar::currentChanged, this, [this](int tabIdx) {
        applyTabLimit();   // a hidden tab was picked from the list, or one was left
        if (thePrefs.showActiveDownloadsBold())
            relayoutTabs();   // the bold tab moved
        emit currentCategoryChanged(
            tabIdx >= 0 ? int(tabData(tabIdx).toLongLong()) : 0);
    });

    // Right-click is the only way into the category editor, as in MFC. A click
    // on empty tab-bar space (tabAt returns -1) still opens the menu, because
    // that is how "Add Category..." is reached before any category exists.
    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        showCategoryMenu(tabAt(pos), mapToGlobal(pos));
    });

    // Double-click edits, matching srchybrid/TransferWnd.cpp:1253-1262.
    connect(this, &QTabBar::tabBarDoubleClicked, this, &CategoryTabBar::editCategory);

    // Drag to reorder, as MFC's tab control does (OnTabMovement,
    // srchybrid/TransferWnd.cpp:1264-1291). QTabBar moves the tab itself and
    // tells us afterwards, once per tab crossed; the moves add up here and go
    // to the daemon as one reorder on release. Was: one send per step against
    // a stale oldIndex list, which swapped the categories of two tabs' files.
    setMovable(true);
    connect(this, &QTabBar::tabMoved, this, [this](int from, int to) {
        if (!m_reorder)
            m_reorder = Reorder{m_categories, m_categoryOldIndex};
        if (from < m_reorder->categories.size() && to < m_reorder->categories.size()) {
            m_reorder->categories.move(from, to);
            m_reorder->oldIndex.move(from, to);
        }
        // a move announced after the release (animation end) commits by itself
        if (!(QGuiApplication::mouseButtons() & Qt::LeftButton))
            QTimer::singleShot(0, this, &CategoryTabBar::commitReorder);
    });

    // Download rows dropped on a tab (MFC CTransferWnd::OnLButtonUp)
    setAcceptDrops(true);
    setFocusPolicy(Qt::StrongFocus);   // a clicked tab takes the arrow keys
}

QMimeData* CategoryTabBar::rowsMime(const QStringList& ids)
{
    if (ids.isEmpty())
        return nullptr;
    auto* mime = new QMimeData;
    mime->setData(QLatin1String(kDownloadsMime), ids.join(QLatin1Char('\n')).toUtf8());
    return mime;
}

int CategoryTabBar::currentCategory() const
{
    return currentIndex() >= 0 ? int(tabData(currentIndex()).toLongLong()) : 0;
}

QString CategoryTabBar::categoryTitle(int index) const
{
    if (index == 0)
        return tr("All");
    if (index > 0 && index < m_categories.size())
        return categoryNames().at(index);

    // A download can outlive the category it names — a stale part.met, a stale
    // .nzbstate, or a list edited by another GUI. Showing the bare index says
    // more than an empty cell would.
    return tr("Cat %1").arg(index);
}

QStringList CategoryTabBar::categoryNames() const
{
    QStringList names;
    names.reserve(m_categories.size());
    for (int i = 0; i < m_categories.size(); ++i)
        names.append(i == 0 ? tr("All") : m_categories.at(i).title);
    return uniqueCategoryTitles(names);
}

void CategoryTabBar::requestCategories()
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    m_ipc->sendRequest(IpcMessage(IpcMsgType::GetCategories), [this](const IpcMessage& resp) {
        if (!resp.fieldBool(0))
            return;

        QStringList shownTitles;
        for (const DownloadCategory& c : std::as_const(m_categories))
            shownTitles << c.title;
        m_categories.clear();
        m_categoryOldIndex.clear();
        for (const auto& value : resp.fieldArray(1)) {
            if (!value.isMap())
                continue;
            const QCborMap map = value.toMap();

            DownloadCategory cat;
            cat.title = map.value(QStringLiteral("title")).toString();
            cat.incomingPath = map.value(QStringLiteral("incoming")).toString();
            cat.comment = map.value(QStringLiteral("comment")).toString();
            cat.autocat = map.value(QStringLiteral("autocat")).toString();
            cat.autocatIsRegexp = map.value(QStringLiteral("autocatRegexp")).toBool(false);
            cat.regexp = map.value(QStringLiteral("regexp")).toString();
            cat.color = static_cast<quint32>(
                map.value(QStringLiteral("color")).toInteger(kCategoryColorAuto));
            cat.prio = static_cast<quint8>(map.value(QStringLiteral("prio")).toInteger(cat.prio));
            cat.filter = static_cast<int>(map.value(QStringLiteral("filter")).toInteger(0));
            cat.filterNeg = map.value(QStringLiteral("filterNeg")).toBool(false);
            cat.care4all = map.value(QStringLiteral("care4all")).toBool(false);
            cat.downloadInAlphabeticalOrder = map.value(QStringLiteral("alphabetical")).toBool(false);
            // Index 0's resolved path is the global incoming dir — the folder an
            // unset category falls back to, and the sensible starting point for
            // the browse button.
            if (m_categories.isEmpty())
                m_defaultIncomingDir = map.value(QStringLiteral("resolvedIncoming")).toString();

            m_categories.append(cat);
            m_categoryOldIndex.append(static_cast<int>(
                map.value(QStringLiteral("index")).toInteger(m_categories.size() - 1)));
        }

        // The daemon guarantees index 0; a reply without it would leave the tab
        // bar empty and the list behind it unreachable.
        if (m_categories.isEmpty()) {
            m_categories.append(DownloadCategory{.title = tr("All")});
            m_categoryOldIndex.append(0);
        }

        // mid tab drag: rebuild on release instead, a rebuild ends the drag.
        // The echo of our own last send changes nothing the drag builds on.
        QStringList titles;
        for (const DownloadCategory& c : std::as_const(m_categories))
            titles << c.title;
        if (m_mouseDown || m_reorder)
            m_rebuildPending = m_rebuildPending || titles != shownTitles;
        else
            rebuildTabs();
        emit categoriesReloaded();
    });
}

void CategoryTabBar::applyCategories(const QList<DownloadCategory>& categories)
{
    if (categories.size() != m_categories.size())
        return;   // a structural change is not this function's job
    sendCategories(categories, m_categoryOldIndex);
}

QString CategoryTabBar::viewFilterTitle(int filter)
{
    using namespace CategoryViewFilter;
    switch (filter) {
    case All:           return tr("All");
    case Uncategorized: return tr("Uncategorized");
    case Incomplete:    return tr("Incomplete");
    case Completed:     return tr("Completed");
    case Waiting:       return tr("Waiting");
    case Downloading:   return tr("Downloading");
    case Erroneous:     return tr("Erroneous");
    case Paused:        return tr("Paused");
    case SeenComplete:  return tr("Ever Seen Complete");
    case Video:         return tr("Video");
    case Audio:         return tr("Audio");
    case Archive:       return tr("Archive");
    case CDImage:       return tr("CD-Image");
    case Document:      return tr("Document");
    case Picture:       return tr("Picture");
    case Program:       return tr("Program");
    case RegExp:        return tr("Regular Expression");
    case Collection:    return tr("Collection");
    default:            return {};
    }
}

QString CategoryTabBar::tabLabel(int index) const
{
    // MFC EditCatTabLabel (srchybrid/TransferWnd.cpp:1044-1086): "All" reads as its
    // filter, a category as "title (filter)", a negated filter with a leading "!"
    // and a regular expression as itself in quotes.
    QString label = index == 0 ? QString{} : categoryTitle(index);
    if (index < m_categories.size()) {
        const DownloadCategory& cat = m_categories.at(index);
        if (!m_viewFilters) {
            if (index == 0)
                label = tr("All");
        } else if (index == 0 || cat.filter > 0) {
            QString filter = cat.filterNeg ? QStringLiteral("!") : QString{};
            filter += cat.filter == CategoryViewFilter::RegExp
                ? QStringLiteral("\"%1\"").arg(cat.regexp) : viewFilterTitle(cat.filter);
            label += index == 0 ? filter : QStringLiteral(" (%1)").arg(filter);
        }
    } else if (index == 0) {
        label = tr("All");
    }
    if (index < m_tabInfo.size() && !m_tabInfo.at(index).isEmpty())
        label += u' ' + m_tabInfo.at(index);
    return label;
}

void CategoryTabBar::setTabInfo(const QStringList& info)
{
    if (info == m_tabInfo)
        return;
    m_tabInfo = info;
    for (int i = 0; i < count(); ++i)
        setTabText(i, tabLabel(static_cast<int>(tabData(i).toLongLong())));
}

void CategoryTabBar::setViewFilter(int index, int filter)
{
    if (index < 0 || index >= m_categories.size())
        return;

    auto categories = m_categories;
    DownloadCategory& cat = categories[index];
    if (filter == CategoryViewFilter::All)
        cat.filterNeg = false;   // nothing to negate
    cat.filter = filter;

    // A regular expression filter with no expression: ask for one, as MFC does
    if (filter == CategoryViewFilter::RegExp && cat.regexp.isEmpty()) {
        CategoryDialog dialog(cat, m_defaultIncomingDir, this, m_ipc);
        if (dialog.exec() == QDialog::Accepted) {
            const int chosen = cat.filter;
            cat = dialog.category();
            cat.filter = chosen;
        }
        if (cat.regexp.isEmpty())
            cat.filter = CategoryViewFilter::All;
    }
    sendCategories(categories, m_categoryOldIndex);
}

void CategoryTabBar::addViewFilterMenu(QMenu* menu, int index)
{
    if (!menu || index < 0 || index >= m_categories.size())
        return;

    using namespace CategoryViewFilter;
    const DownloadCategory& cat = m_categories.at(index);
    const bool ext = thePrefs.showExtControls();
    auto* filterMenu = menu->addMenu(menuIcon("SearchParams.ico"), tr("Select View Filter"));

    const auto addMode = [this, filterMenu, index, &cat](int mode) {
        auto* act = filterMenu->addAction(viewFilterTitle(mode), this,
                                          [this, index, mode] { setViewFilter(index, mode); });
        act->setCheckable(true);
        act->setChecked(cat.filter == mode);
        return act;
    };

    addMode(All);
    // Only a tab that looks at every download can ask for the unfiled ones
    addMode(Uncategorized)->setEnabled(index == 0 || cat.care4all);
    if (index != 0 && ext) {
        addMode(RegExp);
        auto* everyFile = filterMenu->addAction(tr("Evaluate All Files"), this, [this, index] {
            auto categories = m_categories;
            categories[index].care4all = !categories[index].care4all;
            sendCategories(categories, m_categoryOldIndex);
        });
        everyFile->setCheckable(true);
        everyFile->setChecked(cat.care4all);
    }
    // The rarer filters are advanced mode only, unless the tab already uses one
    const auto addFilterMode = [&](int mode) {
        static constexpr int kRare[] = {Erroneous, SeenComplete, CDImage, Program, Collection};
        // find, not ranges::contains: GCC 12 (Ubuntu 22.04 build) lacks it
        if (ext || cat.filter == mode || std::ranges::find(kRare, mode) == std::end(kRare))
            addMode(mode);
    };
    filterMenu->addSeparator();
    for (const int mode : {Incomplete, Completed, Waiting, Downloading, Erroneous, Paused, SeenComplete})
        addFilterMode(mode);
    filterMenu->addSeparator();
    for (const int mode : {Video, Audio, Archive, CDImage, Document, Picture, Program, Collection})
        addFilterMode(mode);

    if (ext) {
        filterMenu->addSeparator();
        auto* negate = filterMenu->addAction(tr("Negate Filter"), this, [this, index] {
            auto categories = m_categories;
            categories[index].filterNeg = !categories[index].filterNeg;
            sendCategories(categories, m_categoryOldIndex);
        });
        negate->setCheckable(true);
        negate->setChecked(cat.filterNeg);
        negate->setEnabled(cat.filter > 0);
    }
}

QString CategoryTabBar::assignMenuText()
{
    return tr("Assign To Category");
}

QMenu* CategoryTabBar::addAssignMenu(QMenu* menu, const std::function<void(int category)>& assign, bool anyFiled)
{
    auto* catMenu = menu->addMenu(menuIcon("Category.ico"), assignMenuText());
    fillAssignMenu(catMenu, assign, anyFiled);
    return catMenu;
}

void CategoryTabBar::fillAssignMenu(QMenu* menu, const std::function<void(int category)>& assign, bool anyFiled)
{
    // "New..." first: make a category and file the selection in it (MFC MP_NEWCAT)
    menu->addAction(tr("New..."), this, [this, assign] { addCategory(assign); });
    // Index 0 is not a category to assign *to*: MFC says "(Unassign)", not "All"
    // (srchybrid/DownloadListCtrl.cpp:1170)
    menu->addAction(tr("(Unassign)"), this, [assign] { assign(0); })->setEnabled(anyFiled);
    if (m_categories.size() > 1)
        menu->addSeparator();
    const QStringList names = categoryNames();
    for (int i = 1; i < names.size(); ++i)
        menu->addAction(QString(names.at(i)).replace(u'&', QStringLiteral("&&")), this, [assign, i] { assign(i); });
}

void CategoryTabBar::popupAssignMenu(const std::function<void(int category)>& assign)
{
    QMenu menu(this);
    fillAssignMenu(&menu, assign);
    menu.exec(QCursor::pos());
}

void CategoryTabBar::showCategoryMenu(int tabIndex, const QPoint& globalPos)
{
    const int index = tabIndex >= 0 ? tabIndex : 0;
    const bool isAll = index == 0;

    QMenu menu(this);
    menu.addSection(isAll ? tr("Category") : tr("Category (%1)").arg(categoryTitle(index)));

    // Whatever this network can do to a whole category goes here, above the
    // entries that edit the category itself.
    emit menuRequested(&menu, index);

    if (!menu.isEmpty())
        menu.addSeparator();

    // MFC's MP_HM_OPENINC (srchybrid/TransferWnd.cpp:1021). The daemon may be on
    // another machine, so the shared helper decides between the file manager and
    // the browse page; "!N" is how that page addresses a category root.
    menu.addAction(tr("&Open Incoming Folder"), this, [this, index] {
        const QString localPath = index > 0 && index < m_categories.size()
                                          && !m_categories.at(index).incomingPath.isEmpty()
                                      ? m_categories.at(index).incomingPath
                                      : m_defaultIncomingDir;
        const QString relPath = localPath == m_defaultIncomingDir
                                    ? QString{}
                                    : QStringLiteral("!%1").arg(index);
        openIncomingFolder(m_ipc, m_streamToken, localPath, relPath);
    });

    menu.addSeparator();
    menu.addAction(tr("Add Category..."), this, &CategoryTabBar::addCategoryInteractive);
    auto* editAct =
        menu.addAction(tr("Edit Category..."), this, [this, index] { editCategory(index); });
    auto* removeAct =
        menu.addAction(tr("Remove Category"), this, [this, index] { removeCategory(index); });
    // "All" is not a category the user owns — it has no folder, no colour and no
    // place in the list. MFC greys the same two entries on index 0
    // (srchybrid/TransferWnd.cpp:766-767).
    editAct->setEnabled(!isAll);
    removeAct->setEnabled(!isAll);

    menu.exec(globalPos);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void CategoryTabBar::applyDisplayOptions()
{
    applyTabLimit();
    relayoutTabs();
}

bool CategoryTabBar::event(QEvent* event)
{
    const bool handled = QTabBar::event(event);
    // the list button goes with the bar (Transfers hides it over the client lists)
    if (event->type() == QEvent::ShowToParent || event->type() == QEvent::HideToParent)
        applyTabLimit();
    return handled;
}

bool CategoryTabBar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched != m_listButton)
        return QTabBar::eventFilter(watched, event);
    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove:
    case QEvent::Drop: {
        auto* drop = static_cast<QDropEvent*>(event);
        if (!drop->mimeData()->hasFormat(QLatin1String(kDownloadsMime)))
            return false;
        drop->acceptProposedAction();
        m_listButton->setDown(event->type() != QEvent::Drop);
        if (event->type() == QEvent::Drop) {
            // not inside the drop: the drag source waits for it
            QTimer::singleShot(0, this, [this, ids = idsOf(drop->mimeData())] {
                popupAssignMenu([this, ids](int category) { emit downloadsDropped(category, ids); });
            });
        }
        return true;
    }
    case QEvent::DragLeave:
        m_listButton->setDown(false);
        return false;
    default:
        return false;
    }
}

void CategoryTabBar::keyPressEvent(QKeyEvent* event)
{
    if (event->key() != Qt::Key_Left && event->key() != Qt::Key_Right) {
        QTabBar::keyPressEvent(event);
        return;
    }
    // QTabBar skips the tabs past the limit: show the next one first
    const bool forward = (event->key() == Qt::Key_Right) != isRightToLeft();
    const int next = currentIndex() + (forward ? 1 : -1);
    if (next < 0 || next >= count())
        return;
    setTabVisible(next, true);
    setCurrentIndex(next);
}

void CategoryTabBar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton)
        m_mouseDown = true;
    QTabBar::mousePressEvent(event);
}

void CategoryTabBar::mouseReleaseEvent(QMouseEvent* event)
{
    QTabBar::mouseReleaseEvent(event);
    if (event->button() != Qt::LeftButton)
        return;
    m_mouseDown = false;
    // after the release animation has had its turn
    QTimer::singleShot(0, this, &CategoryTabBar::commitReorder);
}

void CategoryTabBar::dragEnterEvent(QDragEnterEvent* event)
{
    if (!event->mimeData()->hasFormat(QLatin1String(kDownloadsMime))) {
        QTabBar::dragEnterEvent(event);
        return;
    }
    event->acceptProposedAction();
}

void CategoryTabBar::dragMoveEvent(QDragMoveEvent* event)
{
    if (!event->mimeData()->hasFormat(QLatin1String(kDownloadsMime))) {
        QTabBar::dragMoveEvent(event);
        return;
    }
    const int tab = dropTabAt(event->position().toPoint());
    if (tab != m_dropTab) {
        m_dropTab = tab;
        update();
    }
    if (tab >= 0)
        event->acceptProposedAction();
    else
        event->ignore();
}

void CategoryTabBar::dragLeaveEvent(QDragLeaveEvent* event)
{
    m_dropTab = -1;
    update();
    QTabBar::dragLeaveEvent(event);
}

void CategoryTabBar::dropEvent(QDropEvent* event)
{
    if (!event->mimeData()->hasFormat(QLatin1String(kDownloadsMime))) {
        QTabBar::dropEvent(event);
        return;
    }
    const int tab = dropTabAt(event->position().toPoint());
    m_dropTab = -1;
    update();
    if (tab < 0) {
        event->ignore();
        return;
    }
    const QStringList hashes = idsOf(event->mimeData());
    event->acceptProposedAction();
    if (!hashes.isEmpty())
        emit downloadsDropped(int(tabData(tab).toLongLong()), hashes);
}

void CategoryTabBar::paintEvent(QPaintEvent* event)
{
    QTabBar::paintEvent(event);
    if (m_dropTab < 0 || m_dropTab >= count())
        return;
    // MFC selects the tab under the drag; selecting here would refilter the list
    QPainter painter(this);
    QColor fill = palette().color(QPalette::Highlight);
    fill.setAlpha(70);
    const QRect r = tabRect(m_dropTab).adjusted(1, 1, -1, -1);
    painter.fillRect(r, fill);
    painter.setPen(palette().color(QPalette::Highlight));
    painter.drawRect(r.adjusted(0, 0, -1, -1));
}

void CategoryTabBar::rebuildTabs(int selectCategory)
{
    // Remember the *category*, not the tab position: a removed category shifts
    // every tab behind it, and restoring by index would silently move the user
    // to a different one.
    const int64_t currentCat = selectCategory >= 0 ? selectCategory
                             : currentIndex() >= 0 ? tabData(currentIndex()).toLongLong() : 0;
    m_rebuildPending = false;
    int restoreIdx = 0;

    {
        // Scoped rather than function-wide, because the re-announcement below
        // has to escape it. Blocked so a half-built bar cannot momentarily
        // filter to a category that is about to move.
        const QSignalBlocker blocker(this);

        while (count() > 0)
            removeTab(0);

        // One tab per category, in list order — the order *is* the identity,
        // since that index is what part.met and .nzbstate store. Index 0 is the
        // "All" tab.
        for (int i = 0; i < m_categories.size(); ++i) {
            const int idx = addTab(tabLabel(i));
            setTabData(idx, QVariant::fromValue(static_cast<int64_t>(i)));

            if (!m_categories.at(i).comment.isEmpty())
                setTabToolTip(idx, m_categories.at(i).comment);

            // MFC colours the tab text, not its background (SetTabTextColor,
            // srchybrid/TransferWnd.cpp:1035). kCategoryColorAuto means "leave
            // the theme alone", which is not the same as black.
            if (m_categories.at(i).color != kCategoryColorAuto)
                setTabTextColor(idx, QColor::fromRgb(m_categories.at(i).color));
        }

        for (int i = 0; i < count(); ++i) {
            if (tabData(i).toLongLong() == currentCat) {
                restoreIdx = i;
                break;
            }
        }
        setCurrentIndex(restoreIdx);
    }
    applyTabLimit();

    // The blocker suppressed currentChanged, so whoever is filtering still holds
    // whatever the previous tab set. Re-announce the tab actually selected now,
    // and synchronously — the caller expects the filter to be in step by the
    // time this returns.
    emit currentCategoryChanged(int(tabData(restoreIdx).toLongLong()));
}

void CategoryTabBar::applyTabLimit()
{
    const int limit = thePrefs.categoryTabLimit();
    const bool over = limit > 0 && count() - 1 > limit;   // "All" is not counted
    const int current = currentIndex();
    for (int i = 0; i < count(); ++i)
        setTabVisible(i, !over || i <= limit || i == current);
    if (!m_listButton)
        return;
    m_listButton->setVisible(over && !isHidden());
    m_listButton->setToolTip(over ? tr("All %1 categories").arg(count() - 1) : QString());
}

void CategoryTabBar::fillListMenu()
{
    m_listMenu->clear();
    auto* group = new QActionGroup(m_listMenu);
    connect(m_listMenu, &QMenu::aboutToHide, group, &QObject::deleteLater);
    const QStringList names = categoryNames();
    QList<CategoryListRow> rows{{0, 0, categoryTitle(0)}};
    if (thePrefs.categoryListGroups()) {
        rows += groupCategoryTitles(names, thePrefs.categoryGroupSeparators());
    } else {
        for (int i = 1; i < names.size(); ++i)
            rows.append({i, 0, names.at(i)});
    }
    for (const CategoryListRow& row : std::as_const(rows)) {
        const int category = row.category;
        const QString indent(row.depth * 4, u' ');
        if (category < 0) {   // heading: a group without a category of its own
            m_listMenu->addAction(indent + QString(row.text).replace(u'&', QStringLiteral("&&")))->setEnabled(false);
            continue;
        }
        QString text = tabLabel(category);
        if (category > 0)   // the label starts with the title
            text = indent + row.text + text.sliced(names.at(category).size());
        // the tab info has a total already
        if (m_rowCounter && m_tabInfo.value(category).isEmpty())
            text += QStringLiteral(" (%1)").arg(m_rowCounter(category));
        auto* act = m_listMenu->addAction(text.replace(u'&', QStringLiteral("&&")), this, [this, category] {
            for (int tab = 0; tab < count(); ++tab) {
                if (tabData(tab).toLongLong() != category)
                    continue;
                setTabVisible(tab, true);
                setCurrentIndex(tab);
                return;
            }
        });
        act->setCheckable(true);
        act->setChecked(category == currentCategory());
        group->addAction(act);
        if (category > 0 && category < m_categories.size() && m_categories.at(category).color != kCategoryColorAuto) {
            QPixmap swatch(12, 12);
            swatch.fill(QColor::fromRgb(m_categories.at(category).color));
            act->setIcon(QIcon(swatch));
        }
        if (category == 0)
            m_listMenu->addSeparator();
    }
    m_listMenu->addSeparator();
    m_listMenu->addAction(tr("Add Category..."), this, &CategoryTabBar::addCategoryInteractive);
}

void CategoryTabBar::sendCategories(const QList<DownloadCategory>& categories,
                                    const QList<int>& oldIndex)
{
    if (!m_ipc || !m_ipc->isConnected())
        return;

    QCborArray rows;
    for (int i = 0; i < categories.size(); ++i) {
        const auto& cat = categories.at(i);
        rows.append(QCborMap{
            // -1 for an entry the user just created: nothing points at it yet.
            {QStringLiteral("oldIndex"),      i < oldIndex.size() ? oldIndex.at(i) : -1},
            {QStringLiteral("title"),         cat.title},
            {QStringLiteral("incoming"),      cat.incomingPath},
            {QStringLiteral("comment"),       cat.comment},
            {QStringLiteral("autocat"),       cat.autocat},
            {QStringLiteral("autocatRegexp"), cat.autocatIsRegexp},
            {QStringLiteral("regexp"),        cat.regexp},
            {QStringLiteral("color"),         static_cast<qint64>(cat.color)},
            {QStringLiteral("prio"),          static_cast<int>(cat.prio)},
            {QStringLiteral("filter"),        cat.filter},
            {QStringLiteral("filterNeg"),     cat.filterNeg},
            {QStringLiteral("care4all"),      cat.care4all},
            {QStringLiteral("alphabetical"),  cat.downloadInAlphabeticalOrder},
        });
    }

    // What the daemon holds once this lands, so a second edit before the
    // refetch below maps from the right indices (IPC keeps the order)
    m_categories = categories;
    m_categoryOldIndex.clear();
    for (int i = 0; i < categories.size(); ++i)
        m_categoryOldIndex.append(i);

    IpcMessage msg(IpcMsgType::SetCategories);
    msg.append(rows);
    m_ipc->sendRequest(msg, [this](const IpcMessage& resp) {
        if (!resp.isValid())
            return;   // connection dropped: the refetch below could not run either
        if (!resp.fieldBool(0)) {
            StatusBarNotifier::post(
                tr("Could not save categories: %1").arg(resp.field(1).toString()));
        }
        // Refetch either way: on success to pick up what the daemon sanitised (a
        // folder it refused, say), on failure to get back in step with what is
        // actually stored.
        requestCategories();
    });
}

void CategoryTabBar::addCategoryInteractive()
{
    addCategory({});
}

void CategoryTabBar::addCategory(std::function<void(int index)> onCreated)
{
    CategoryDialog dialog(DownloadCategory{}, m_defaultIncomingDir, this, m_ipc);
    if (dialog.exec() != QDialog::Accepted)
        return;

    auto categories = m_categories;
    auto oldIndex = m_categoryOldIndex;
    categories.append(dialog.category());
    oldIndex.append(-1); // brand new — no downloads point at it yet

    if (onCreated) {
        // The new entry goes last; it exists once the daemon's list comes back
        const int newIndex = static_cast<int>(categories.size()) - 1;
        auto* once = new QObject(this);
        connect(this, &CategoryTabBar::categoriesReloaded, once,
                [this, once, newIndex, onCreated = std::move(onCreated)] {
            once->deleteLater();
            if (newIndex < m_categories.size())
                onCreated(newIndex);
        });
    }
    sendCategories(categories, oldIndex);
}

std::function<void(std::function<void(int index, const QStringList& names)>)>
CategoryTabBar::newCategoryFn()
{
    return [bar = QPointer<CategoryTabBar>(this)](std::function<void(int, const QStringList&)> done) {
        if (!bar)
            return;
        bar->addCategory([bar, done = std::move(done)](int index) {
            if (bar)
                done(index, bar->categoryNames());
        });
    };
}

void CategoryTabBar::editCategory(int index)
{
    if (index <= 0 || index >= m_categories.size())
        return;

    CategoryDialog dialog(m_categories.at(index), m_defaultIncomingDir, this, m_ipc);
    if (dialog.exec() != QDialog::Accepted)
        return;

    auto categories = m_categories;
    categories[index] = dialog.category();
    sendCategories(categories, m_categoryOldIndex);
}

void CategoryTabBar::removeCategory(int index)
{
    if (index <= 0 || index >= m_categories.size())
        return;

    // Removing renumbers: the downloads in this category fall back to "All" and
    // everything behind it shifts down one. Worth saying out loud, because the
    // list is the only place that mapping is recorded.
    if (QMessageBox::question(this, tr("Remove Category"),
                              tr("Remove the category \"%1\"?\n\n"
                                 "Its downloads keep their files and move to All.")
                                  .arg(categoryTitle(index)))
        != QMessageBox::Yes)
    {
        return;
    }

    // A plain removal: the surviving entries carry their old indices with them,
    // so the daemon moves each download to wherever its category ended up and
    // sends the ones that named this category back to All.
    auto categories = m_categories;
    auto oldIndex = m_categoryOldIndex;
    categories.removeAt(index);
    oldIndex.removeAt(index);

    sendCategories(categories, oldIndex);
}

void CategoryTabBar::commitReorder()
{
    if (!m_reorder) {
        if (m_rebuildPending && !m_mouseDown)
            rebuildTabs();
        return;
    }
    if (m_mouseDown)
        return;   // the release commits
    Reorder reorder = std::move(*m_reorder);
    m_reorder.reset();

    bool unchanged = true;
    for (int i = 0; i < reorder.oldIndex.size(); ++i)
        unchanged = unchanged && reorder.oldIndex.at(i) == m_categoryOldIndex.value(i, -2);
    // Index 0 is "All" and is pinned — MFC refuses the same move. A reload during
    // the drag, or a size change, means the moves no longer fit: put the bar back.
    if (unchanged || reorder.oldIndex.value(0) != 0
        || reorder.categories.size() != m_categories.size() || m_rebuildPending) {
        rebuildTabs();
        return;
    }

    // keep the category the user had selected, at its new position
    const int currentCat = currentIndex() >= 0 ? int(tabData(currentIndex()).toLongLong()) : 0;
    const int newCurrent = std::max(0, int(reorder.oldIndex.indexOf(m_categoryOldIndex.value(currentCat, currentCat))));
    sendCategories(reorder.categories, reorder.oldIndex);
    rebuildTabs(newCurrent);
}

int CategoryTabBar::dropTabAt(const QPoint& pos) const
{
    const int tab = tabAt(pos);
    if (tab < 0)
        return -1;
    // MFC: anywhere from "All", elsewhere not onto the tab shown (care4all tabs too)
    const int target = int(tabData(tab).toLongLong());
    const int current = currentCategory();
    return current == 0 || target != current ? tab : -1;
}

void CategoryTabBar::relayoutTabs()
{
    // A font change makes QTabBar drop its cached text sizes and lay the tabs out again
    QEvent event(QEvent::FontChange);
    QApplication::sendEvent(this, &event);
    update();
}

} // namespace eMule
