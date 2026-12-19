#include "pch.h"
/// @file AddEd3kFolderDialog.cpp
/// @brief Add an ed3k folder as a torrent is added — implementation.

#include "dialogs/AddEd3kFolderDialog.h"

#include "app/IpcClient.h"
#include "controls/FileCheckButtons.h"
#include "controls/TorrentFileTree.h"
#include "prefs/Preferences.h"
#include "utils/ArgStr.h"
#include "utils/AsyncMessageBox.h"
#include "utils/Ed3kFolderFile.h"
#include "utils/IpcFeedback.h"
#include "utils/Log.h"
#include "utils/ModalHost.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSet>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace eMule {

namespace {

enum Column { ColName, ColSize };
constexpr int kKeepOption = 0;

PasteTextDialog::Chrome chromeFor(const AddEd3kFolderDialog::Context& ctx, bool existed)
{
    PasteTextDialog::Chrome c;
    c.title = AddEd3kFolderDialog::tr("Add ed3k Folder");
    c.iconPath = QStringLiteral(":/icons/FolderOpen.ico");
    c.label = AddEd3kFolderDialog::tr("Files to download:");
    c.acceptText = AddEd3kFolderDialog::tr("Download");
    c.defaultSize = QSize(560, 480);
    c.readOnlyText = true;
    c.queueCategories = ctx.categories;
    c.categoryOnly = true;
    c.newCategory = ctx.newCategory;
    // one taken before has its folder already
    if (!existed)
        c.savePathLabel = AddEd3kFolderDialog::tr("Save to:");
    c.pausedOption = true;
    c.optionLabels = {AddEd3kFolderDialog::tr("Keep up to date: download new versions by themselves")};
    return c;
}

} // namespace

void AddEd3kFolderDialog::openLink(const Context& ctx, const QString& link)
{
    if (!ctx.ipc)
        return;
    ctx.ipc->openEd3kFolder(link, {}, {}, [ctx, parent = QPointer(ctx.parent), link](const Ipc::IpcMessage& reply) {
        if (parent)
            showOpened(ctx, link, reply);
    });
}

void AddEd3kFolderDialog::openFile(const Context& ctx, const QString& path)
{
    if (!ctx.ipc)
        return;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > gui::kMaxEd3kFolderFile) {
        AsyncMessageBox::warning(ctx.parent, tr("Add ed3k Folder"), tr("Cannot read %1.").arg(QFileInfo(path).fileName()));
        return;
    }
    // its bytes: the core may run on another machine
    ctx.ipc->openEd3kFolder({}, file.readAll(), QFileInfo(path).completeBaseName(),
                            [ctx, parent = QPointer(ctx.parent)](const Ipc::IpcMessage& reply) {
                                if (parent)
                                    showOpened(ctx, {}, reply);
                            });
}

void AddEd3kFolderDialog::openFound(const Context& ctx, const QString& root, qint64 size, const QString& name)
{
    if (!ctx.ipc)
        return;
    ctx.ipc->openEd3kFoundFolder(root, size, name, [ctx, parent = QPointer(ctx.parent)](const Ipc::IpcMessage& reply) {
        if (parent)
            showOpened(ctx, {}, reply);
    });
}

AddEd3kFolderDialog::AddEd3kFolderDialog(const Context& ctx, const QCborMap& set, bool existed, const QString& link)
    : PasteTextDialog(chromeFor(ctx, existed), ctx.parent)
    , m_ipc(ctx.ipc)
    , m_taken(ctx.taken)
    , m_id(set.value(QStringLiteral("id")).toInteger())
    , m_existed(existed)
    , m_link(link)
{
    setSavePathBrowsable(m_ipc && m_ipc->isLocalConnection());
    setQueueCategory(existed ? int(set.value(QStringLiteral("category")).toInteger()) : ctx.category);
    setQueuePaused(thePrefs.addNewFilesPaused());

    m_tree = new QTreeWidget(this);
    m_tree->setHeaderLabels({tr("File Name"), tr("Size")});
    m_tree->setUniformRowHeights(true);
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setSectionResizeMode(ColName, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(ColSize, QHeaderView::ResizeToContents);
    m_total = new QLabel(this);
    m_total->setWordWrap(true);

    auto* box = new QWidget(this);
    auto* boxLayout = new QVBoxLayout(box);
    boxLayout->setContentsMargins(0, 0, 0, 0);
    boxLayout->addWidget(m_tree, 1);
    boxLayout->addWidget(m_total);
    boxLayout->addWidget(FileCheckButtons::create(box, [this](FileCheckButtons::Bulk mode) {
        FileCheckButtons::applyToLeaves(m_tree, ColName, mode);
    }));
    replaceTextBox(box);

    // one sum for a whole folder ticked
    m_totalTimer = new QTimer(this);
    m_totalTimer->setSingleShot(true);
    m_totalTimer->setInterval(0);
    connect(m_totalTimer, &QTimer::timeout, this, &AddEd3kFolderDialog::updateTotal);
    connect(m_tree, &QTreeWidget::itemChanged, m_totalTimer, qOverload<>(&QTimer::start));

    if (ctx.offerWebsite && link.startsWith(QStringLiteral("ed3k:set?"), Qt::CaseInsensitive)) {
        QPushButton* site = addActionButton(tr("Open as Website"));
        connect(site, &QPushButton::clicked, this, [this] {
            if (!m_ipc)
                return;
            // name.md §6.1: the website server follows it for the user; no website: it offers it back
            m_ipc->requestEd3kSetSite(m_link, [](const Ipc::IpcMessage& reply) {
                const QString url = reply.fieldMap(1).value(QStringLiteral("url")).toString();
                if (reply.fieldBool(0) && !url.isEmpty())
                    QDesktopServices::openUrl(QUrl(url));
                else
                    logWarning(QStringLiteral("ed3k: no website server to open the set in"));
            });
            reject();
        });
    }

    m_pollTimer = new QTimer(this);
    m_pollTimer->setInterval(1000);
    connect(m_pollTimer, &QTimer::timeout, this, &AddEd3kFolderDialog::poll);
    setSet(set);
    if (m_paths.isEmpty())
        m_pollTimer->start();
}

void AddEd3kFolderDialog::setSet(const QCborMap& set)
{
    const QString title = set.value(QStringLiteral("title")).toString();
    setWindowTitle(title.isEmpty() ? tr("Add ed3k Folder") : tr("Add ed3k Folder: %1").arg(title));
    const bool canUpdate = set.value(QStringLiteral("canUpdate")).toBool();
    setOption(kKeepOption, m_existed && set.value(QStringLiteral("policy")).toInteger() != 0, canUpdate,
              canUpdate ? tr("New files of its author come by themselves. Off: the files stay as they are now.")
                        : tr("This folder is fixed: it has one version only."));

    const QCborArray members = set.value(QStringLiteral("members")).toArray();
    if (members.isEmpty()) {
        const QString error = set.value(QStringLiteral("error")).toString();
        // not found yet: the core asks again by itself, every 1 to 6 h (file-set.md §5.3)
        const bool notFound = set.value(QStringLiteral("listState")).toInteger() == 2;
        m_total->setText(notFound ? tr("File list not found yet. Its author may be offline. It is searched for again every few hours: "
                                       "Download takes all files once it is found.")
                         : error.isEmpty() ? tr("Searching for file list… Download takes all files once it is found.")
                                           : error);
        return;
    }
    m_pollTimer->stop();
    QCborArray files;
    QList<int> checked;
    m_paths.clear();
    m_sizes.clear();
    for (const auto& v : members) {
        const QCborMap m = v.toMap();
        const int index = int(m_paths.size());
        m_paths << m.value(QStringLiteral("path")).toString();
        m_sizes << m.value(QStringLiteral("size")).toInteger();
        files.append(QCborMap{{QStringLiteral("index"), index}, {QStringLiteral("path"), m_paths.constLast()},
                              {QStringLiteral("size"), m_sizes.constLast()}});
        if (!m.value(QStringLiteral("skipped")).toBool())
            checked << index;
    }
    // all at first; one taken before: its choice (none of it taken so far: all)
    if (!m_existed || checked.size() == m_paths.size())
        checked.clear();
    m_tree->setSortingEnabled(false);
    (void)TorrentFileTree::fillCheckable(m_tree, files, ColName, ColSize, checked);
    m_tree->sortByColumn(ColName, Qt::AscendingOrder);
    m_tree->setSortingEnabled(true);
    if (files.size() <= 200)
        m_tree->expandAll();
    else
        m_tree->expandToDepth(0);
    updateTotal();
}

void AddEd3kFolderDialog::done(int result)
{
    m_pollTimer->stop();
    // not taken: the core forgets it
    if (result != Accepted && !m_existed && m_ipc && m_ipc->isConnected())
        m_ipc->unfollowEd3kSet(m_id);
    PasteTextDialog::done(result);
}

void AddEd3kFolderDialog::onAccepted()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Not Connected"), tr("Not connected to the eMule core."));
        return;
    }
    if (!m_paths.isEmpty() && !TorrentFileTree::anyChecked(m_tree, ColName)) {
        QMessageBox::information(this, windowTitle(), tr("Tick at least one file to download."));
        return;
    }
    QCborArray skipped;
    for (const QString& path : skippedPaths())
        skipped.append(path);
    setBusy(true);
    m_ipc->acceptEd3kFolder(m_id,
                            QCborMap{{QStringLiteral("skipped"), skipped},
                                     {QStringLiteral("dir"), savePath()},
                                     {QStringLiteral("category"), queueCategory()},
                                     {QStringLiteral("keep"), option(kKeepOption).value_or(false)},
                                     {QStringLiteral("paused"), queuePaused()}},
                            [self = QPointer(this)](const Ipc::IpcMessage& reply) {
                                if (!self)
                                    return;
                                self->setBusy(false);
                                if (!IpcFeedback::checkOrWarn(reply, self, self->windowTitle()))
                                    return;
                                if (self->m_taken)
                                    self->m_taken();
                                self->accept();
                            });
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void AddEd3kFolderDialog::showOpened(const Context& ctx, const QString& link, const Ipc::IpcMessage& reply)
{
    const QCborMap m = reply.fieldMap(1);
    if (reply.type() != Ipc::IpcMsgType::Result || !reply.fieldBool(0)) {
        const QString why = m.value(QStringLiteral("error")).toString();
        AsyncMessageBox::warning(ctx.parent, tr("Add ed3k Folder"), why.isEmpty() ? tr("The ed3k folder could not be opened.") : why);
        return;
    }
    auto* dlg = new AddEd3kFolderDialog(ctx, m.value(QStringLiteral("set")).toMap(), m.value(QStringLiteral("existed")).toBool(), link);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    ModalHost::open(dlg);
}

void AddEd3kFolderDialog::poll()
{
    if (m_asking || !m_ipc || !m_ipc->isConnected())
        return;
    m_asking = true;
    m_ipc->requestEd3kSet(m_id, [self = QPointer(this)](const Ipc::IpcMessage& reply) {
        if (!self)
            return;
        self->m_asking = false;
        if (self->m_pollTimer->isActive() && reply.type() == Ipc::IpcMsgType::Result && reply.fieldBool(0))
            self->setSet(reply.fieldMap(1));
    });
}

void AddEd3kFolderDialog::updateTotal()
{
    if (m_paths.isEmpty())
        return;
    const QStringList left = skippedPaths();
    const QSet<QString> skipped(left.cbegin(), left.cend());
    qint64 all = 0, size = 0;
    for (qsizetype n = 0; n < m_paths.size(); ++n) {
        all += m_sizes.at(n);
        if (!skipped.contains(m_paths.at(n)))
            size += m_sizes.at(n);
    }
    m_total->setText(tr("%1 of %2 files, %3 of %4")
                         .arg(argStr(m_paths.size() - skipped.size()), argStr(m_paths.size()), argStr(formatByteSize(size)),
                              argStr(formatByteSize(all))));
}

QStringList AddEd3kFolderDialog::skippedPaths() const
{
    if (!TorrentFileTree::anyChecked(m_tree, ColName))
        return m_paths;
    const QList<int> checked = TorrentFileTree::checkedFiles(m_tree, ColName);
    if (checked.isEmpty())
        return {};   // every one is
    const QSet<int> on(checked.cbegin(), checked.cend());
    QStringList out;
    for (int n = 0; n < m_paths.size(); ++n)
        if (!on.contains(n))
            out << m_paths.at(n);
    return out;
}

} // namespace eMule
