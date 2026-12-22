#include "pch.h"
/// @file AddTorrentDialog.cpp
/// @brief Add BitTorrent magnet links or .torrent files — implementation.

#include "dialogs/AddTorrentDialog.h"

#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "controls/FileCheckButtons.h"
#include "controls/TorrentFileTree.h"
#include "prefs/Preferences.h"
#include "utils/Clipboard.h"
#include "utils/StatusBarNotifier.h"
#include "utils/TorrentAdd.h"
#include "utils/TorrentLinks.h"
#include "utils/ScrollMessageBox.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QMessageBox>
#include <QPointer>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <memory>

namespace eMule {

namespace {

enum Column { ColName, ColSize };

/// On a torrent row: its files are listed under it (else it stands for all of them)
constexpr int kListedRole = Qt::UserRole + 10;

PasteTextDialog::Chrome chromeFor(AddTorrentDialog::Mode mode, const QStringList& categories,
                                  PasteTextDialog::NewCategoryFn newCategory)
{
    const bool magnets = mode == AddTorrentDialog::Mode::Magnets;
    PasteTextDialog::Chrome c;
    c.title = magnets ? AddTorrentDialog::tr("Add Magnet Links")
                      : AddTorrentDialog::tr("Add Torrent Files");
    c.iconPath = QStringLiteral(":/icons/Torrent.ico");
    c.label = magnets ? AddTorrentDialog::tr("Magnet links:")
                      : AddTorrentDialog::tr("Torrent files:");
    c.placeholder = magnets
        ? AddTorrentDialog::tr("Paste one or more magnet:?xt=urn:btih:… links here, one per line...")
        : QString();
    c.acceptText = AddTorrentDialog::tr("Download");
    c.defaultSize = magnets ? QSize(500, 300) : QSize(560, 480);
    c.readOnlyText = !magnets;
    c.queueCategories = categories;
    c.categoryOnly = true;   // paused has its own box
    c.newCategory = std::move(newCategory);
    c.savePathLabel = AddTorrentDialog::tr("Save to:");
    c.pausedOption = true;
    c.optionLabels = {AddTorrentDialog::tr("Stop after metadata to pick the files"),
                      AddTorrentDialog::tr("I2P only (anonymous, slower)")};
    return c;
}

} // namespace

AddTorrentDialog::AddTorrentDialog(IpcClient* ipc, Mode mode, const QStringList& items,
                                   QWidget* parent, const QStringList& categories,
                                   NewCategoryFn newCategory, int category)
    : PasteTextDialog(chromeFor(mode, categories, std::move(newCategory)), parent)
    , m_ipc(ipc)
    , m_mode(mode)
{
    setQueueCategory(category);
    // A remote core's folders are not this machine's: type, don't browse
    setSavePathBrowsable(m_ipc && m_ipc->isLocalConnection());
    // the core's prefs as last synced; off = the box sends nothing (the core's default)
    setOption(kStopOption, thePrefs.btStopAfterMetadata(), true,
              m_mode == Mode::Magnets
                  ? tr("Fetches the file list, then stops before any file downloads. "
                       "Untick the files to skip in the Files list, then resume.")
                  : tr("Adds the torrent stopped. Untick the files to skip in the Files list, "
                       "then resume."));
    const bool i2pOn = thePrefs.btI2pMode() != Preferences::kBtI2pOff;
    setOption(kI2pOption, i2pOn && thePrefs.btI2pOnlyNew(), i2pOn,
              i2pOn ? tr("Peers only over I2P: they see an I2P address, never your IP. No DHT; "
                         "the I2P trackers are added.")
                    : tr("Turn on I2P in Options > BitTorrent > I2P first."));

    if (m_mode == Mode::Files) {
        m_paths = items;
        QStringList names;
        for (const QString& p : items)
            names << QFileInfo(p).fileName();
        setLines(names);
        buildFileTree();
    } else if (!items.isEmpty()) {
        setLines(items);
    } else {
        // the clipboard's magnets, if any
        prefill(gui::bitTorrentMagnetsIn(Clipboard::text()));
    }
}

void AddTorrentDialog::onAccepted()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        QMessageBox::warning(this, tr("Not Connected"), tr("Not connected to the eMule core."));
        return;
    }

    QStringList keys;
    QHash<QString, QByteArray> fileData;
    QStringList unreadable;

    if (m_mode == Mode::Magnets) {
        QStringList notMagnets;
        for (const QString& line : lines()) {
            if (gui::isBitTorrentMagnet(line))
                keys << line;
            else
                notMagnets << line;
        }
        keys.removeDuplicates();
        if (!notMagnets.isEmpty()) {
            ScrollMessageBox::warning(this, windowTitle(),
                                 tr("These lines are not BitTorrent magnet links:\n\n%1")
                                     .arg(notMagnets.join(QLatin1Char('\n'))));
            setLines(notMagnets + keys);
            return;
        }
    } else {
        m_wanted.clear();
        QStringList noneTicked;
        for (const QString& path : std::as_const(m_paths)) {
            if (!m_fileData.contains(path)) {
                unreadable << QFileInfo(path).fileName();
                continue;
            }
            // a torrent with no file ticked is not added
            if (QTreeWidgetItem* root = m_roots.value(path)) {
                if (root->data(ColName, kListedRole).toBool()) {   // its files are listed
                    if (!TorrentFileTree::anyChecked(root, ColName)) {
                        noneTicked << root->text(ColName);
                        continue;
                    }
                    if (const QList<int> wanted = TorrentFileTree::checkedFiles(root, ColName); !wanted.isEmpty())
                        m_wanted.insert(path, wanted);
                } else if (root->checkState(ColName) == Qt::Unchecked) {
                    noneTicked << root->text(ColName);
                    continue;
                }
            }
            fileData.insert(path, m_fileData.value(path));
            keys << path;
        }
        if (!unreadable.isEmpty()) {
            ScrollMessageBox::warning(this, windowTitle(),
                                 tr("Cannot read:\n\n%1").arg(unreadable.join(QLatin1Char('\n'))));
        }
        if (keys.isEmpty() && !noneTicked.isEmpty()) {
            QMessageBox::information(this, windowTitle(), tr("Tick at least one file to download."));
            return;
        }
    }

    if (keys.isEmpty())
        return;
    if (keys.size() > kMaxItems) {
        ScrollMessageBox::warning(this, windowTitle(),
                             tr("Please add at most %1 torrents at a time.").arg(kMaxItems));
        return;
    }
    confirmAndSend(keys, fileData);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void AddTorrentDialog::confirmAndSend(const QStringList& keys, const QHash<QString, QByteArray>& fileData)
{
    const bool files = m_mode == Mode::Files;
    QList<gui::KnownTorrentItem> items;
    for (const QString& key : keys) {
        items.append(files ? gui::KnownTorrentItem{{}, fileData.value(key), QFileInfo(key).fileName()}
                           : gui::KnownTorrentItem{key, {}, gui::magnetDisplayName(key)});
    }
    setBusy(true);
    const QPointer<AddTorrentDialog> self(this);
    gui::confirmKnownTorrents(m_ipc, this, windowTitle(), items,
                              [self, keys, fileData](const QList<qsizetype>& keep) {
        if (!self)
            return;
        self->setBusy(false);
        QStringList send;
        for (const qsizetype i : keep)
            send << keys.at(i);
        if (send.isEmpty()) {
            self->accept();
            return;
        }
        self->sendAll(send, fileData);
    });
}

void AddTorrentDialog::sendAll(const QStringList& keys, const QHash<QString, QByteArray>& fileData)
{
    const QString savePath = this->savePath();
    const int category = queueCategory();
    const bool paused = queuePaused();
    const std::optional<bool> i2pOnly = option(kI2pOption);
    const std::optional<bool> stop = option(kStopOption);
    const bool files = m_mode == Mode::Files;
    const QHash<QString, QList<int>> wanted = m_wanted;

    auto added = std::make_shared<int>(0);
    auto problems = std::make_shared<QStringList>();
    auto duplicates = std::make_shared<QStringList>();   // one line each, not a sentence (#176)
    const QPointer<AddTorrentDialog> self(this);

    auto titleOf = [files](const QString& key) {
        return files ? QFileInfo(key).fileName() : gui::magnetDisplayName(key);
    };

    setBusy(true);
    m_ipc->sendBatchRequest(
        keys,
        [files, fileData, wanted, savePath, paused, i2pOnly, stop, category](const QString& key) {
            return files ? gui::torrentFileRequest(fileData.value(key), savePath, paused, i2pOnly, stop,
                                                   wanted.value(key), category)
                         : gui::magnetRequest(key, savePath, paused, i2pOnly, stop, category);
        },
        this,
        [self, added, problems, duplicates] {
            // Off the reply's stack before anything modal opens (NzbAdd.h)
            QTimer::singleShot(0, qApp, [self, added, problems, duplicates] {
                if (!self)
                    return;
                self->setBusy(false);
                if (*added > 0)
                    StatusBarNotifier::post(tr("Added %n torrent(s).", "", *added), 5000);
                if (!duplicates->isEmpty()) {
                    problems->append(tr("%n torrent(s) already in the torrent list:", "", int(duplicates->size()))
                                     + QLatin1Char('\n') + duplicates->join(QLatin1Char('\n')));
                }
                if (!problems->isEmpty()) {
                    ScrollMessageBox::warning(self, self->windowTitle(),
                                         problems->join(QStringLiteral("\n\n")));
                }
                if (self)
                    self->accept();
            });
        },
        [added, problems, duplicates, titleOf](const QString& key, const Ipc::IpcMessage& reply) {
            const gui::BtAddReply r = gui::decodeTorrentAddReply(reply);
            if (r.outcome == gui::BtAddOutcome::Added) {
                ++(*added);
                return;
            }
            if (!r.dropped && r.outcome == gui::BtAddOutcome::Duplicate) {
                duplicates->append(titleOf(key));
                return;
            }
            problems->append(r.dropped ? tr("Could not reach the eMule core.")
                                       : gui::btAddOutcomeText(r.outcome, titleOf(key), r.detail));
        });
}

void AddTorrentDialog::buildFileTree()
{
    setBoxLabel(tr("Files to download:"));
    m_tree = new QTreeWidget(this);
    m_tree->setColumnCount(2);
    m_tree->setHeaderLabels({tr("File Name"), tr("Size")});
    m_tree->setUniformRowHeights(true);
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setSectionResizeMode(ColName, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(ColSize, QHeaderView::ResizeToContents);

    auto* box = new QWidget(this);
    auto* boxLayout = new QVBoxLayout(box);
    boxLayout->setContentsMargins(0, 0, 0, 0);
    boxLayout->addWidget(m_tree, 1);
    boxLayout->addWidget(FileCheckButtons::create(box, [this](FileCheckButtons::Bulk mode) {
        FileCheckButtons::applyToLeaves(m_tree, ColName, mode);
    }));
    replaceTextBox(box);

    for (const QString& path : std::as_const(m_paths)) {
        auto* root = new QTreeWidgetItem(m_tree);
        root->setText(ColName, QFileInfo(path).fileName());
        root->setToolTip(ColName, QDir::toNativeSeparators(path));
        root->setIcon(ColName, skinIcon(QStringLiteral(":/icons/Torrent.ico")));
        root->setData(ColName, TorrentFileTree::kFileIndexRole, -1);
        // auto tristate once the files are listed: a row with only a note under it has no state then
        root->setFlags(root->flags() | Qt::ItemIsUserCheckable);
        root->setCheckState(ColName, Qt::Checked);
        m_roots.insert(path, root);

        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            showNote(root, tr("Cannot read this file."));
            root->setCheckState(ColName, Qt::Unchecked);
            root->setFlags(root->flags() & ~Qt::ItemIsUserCheckable);
            continue;
        }
        m_fileData.insert(path, file.readAll());
        inspect(path);
    }
    if (m_tree->topLevelItemCount() == 1)
        m_tree->expandToDepth(1);   // the torrent and its own folder
    else
        m_tree->expandToDepth(0);
}

void AddTorrentDialog::inspect(const QString& path)
{
    QTreeWidgetItem* root = m_roots.value(path);
    if (!m_ipc || !m_ipc->isConnected()) {
        showNote(root, tr("Not connected to the eMule core: all files download."));
        return;
    }
    showNote(root, tr("Reading the file list…"));

    Ipc::IpcMessage msg(Ipc::IpcMsgType::InspectTorrentFile);
    msg.append(QCborValue(m_fileData.value(path)));
    const QPointer<AddTorrentDialog> self(this);
    m_ipc->sendRequest(std::move(msg), [self, path](const Ipc::IpcMessage& reply) {
        if (!self)
            return;
        QTreeWidgetItem* root = self->m_roots.value(path);
        if (!root)
            return;
        if (!reply.isValid() || !reply.fieldBool(0)) {
            // an older core or a broken file: the add says which
            const QString why = reply.isValid() ? reply.fieldString(1) : QString();
            self->showNote(root, why.isEmpty() ? tr("No file list: all files download.") : why);
            return;
        }
        const QCborArray files = reply.fieldMap(1).value(QStringLiteral("files")).toArray();
        const bool wasChecked = root->checkState(ColName) != Qt::Unchecked;
        qDeleteAll(root->takeChildren());
        self->m_tree->setSortingEnabled(false);
        if (TorrentFileTree::appendCheckable(root, files, ColName, ColSize) == 0) {
            self->showNote(root, tr("No file list: all files download."));
        } else {
            root->setData(ColName, kListedRole, true);
            root->setFlags(root->flags() | Qt::ItemIsAutoTristate);
            if (!wasChecked)   // unticked while reading: keep it so (reaches its files)
                root->setCheckState(ColName, Qt::Unchecked);
        }
        self->m_tree->header()->setSortIndicator(ColName, Qt::AscendingOrder);
        self->m_tree->setSortingEnabled(true);   // sorts, once
        root->setExpanded(true);
        if (self->m_tree->topLevelItemCount() == 1 && root->childCount() == 1)
            root->child(0)->setExpanded(true);   // the torrent's own folder
    });
}

void AddTorrentDialog::showNote(QTreeWidgetItem* root, const QString& text)
{
    qDeleteAll(root->takeChildren());
    auto* note = new QTreeWidgetItem(root);
    note->setText(ColName, text);
    note->setData(ColName, TorrentFileTree::kFileIndexRole, -1);
    note->setForeground(ColName, palette().brush(QPalette::Disabled, QPalette::Text));
    note->setFlags(Qt::ItemIsEnabled);
    root->setExpanded(true);
}

} // namespace eMule
