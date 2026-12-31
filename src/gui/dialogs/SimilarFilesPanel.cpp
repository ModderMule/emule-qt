#include "pch.h"
/// @file SimilarFilesPanel.cpp
/// @brief Similar Files detail tab — see SimilarFilesPanel.h.

#include "controls/RangeSelect.h"
#include "SimilarFilesPanel.h"

#include "app/IpcClient.h"
#include "app/SkinIcons.h"
#include "controls/KnownTypeStyle.h"
#include "prefs/Preferences.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QCborMap>
#include <QHeaderView>
#include <QLabel>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace eMule {

using namespace Ipc;

namespace {
/// Wait this long after the tab shows: walking the list with the tab open sends
/// one scan for the file the user stops on, not one per step.
constexpr int kStartDelayMs = 250;

enum Column { ColScore, ColName, ColSize, ColStatus, ColFolder, ColCount };

/// Sorts numbers by value (score, size), the rest as text
class Item : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;
    bool operator<(const QTreeWidgetItem& other) const override
    {
        const int col = treeWidget() ? treeWidget()->sortColumn() : 0;
        if (col == ColScore || col == ColSize)
            return data(col, Qt::UserRole).toLongLong() < other.data(col, Qt::UserRole).toLongLong();
        return QTreeWidgetItem::operator<(other);
    }
};
} // namespace

SimilarFilesPanel::SimilarFilesPanel(IpcClient* ipc, const QString& fileName, const QString& hash,
                                     bool excludeSame, QWidget* parent)
    : QWidget(parent)
    , m_ipc(ipc)
    , m_fileName(fileName)
    , m_hash(hash)
    , m_excludeSame(excludeSame)
{
}

void SimilarFilesPanel::addTo(QTabWidget* tabs, IpcClient* ipc, const QString& fileName,
                              const QString& hash, bool excludeSame)
{
    if (!tabs || !ipc || fileName.isEmpty() || !thePrefs.showExtControls())
        return;
    auto* page = new SimilarFilesPanel(ipc, fileName, hash, excludeSame);
    if (thePrefs.useOriginalIcons())
        tabs->addTab(page, skinIcon(QStringLiteral(":/icons/SharedFiles.ico")), tr("Similar Files"));
    else
        tabs->addTab(page, tr("Similar Files"));
}

void SimilarFilesPanel::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if (m_started)
        return;
    m_started = true;
    auto* layout = new QVBoxLayout(this);
    m_status = new QLabel(tr("Loading similar files..."));
    m_status->setWordWrap(true);
    m_status->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    layout->addWidget(m_status, 1);
    QTimer::singleShot(kStartDelayMs, this, &SimilarFilesPanel::request);
}

// ── private ────────────────────────────────────────────────────────────

void SimilarFilesPanel::request()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        showMessage(tr("Not connected to the core."));
        return;
    }
    IpcMessage msg(IpcMsgType::FindSimilarFiles);
    msg.append(m_fileName);
    msg.append(m_hash);
    msg.append(m_excludeSame);
    const QPointer<SimilarFilesPanel> self(this);
    m_ipc->sendRequest(std::move(msg), [self](const IpcMessage& resp) {
        if (!self)
            return;   // dialog closed or walked on
        if (!resp.isValid() || !resp.fieldBool(0)) {
            self->showMessage(tr("Could not compare with your files."));
            return;
        }
        self->showRows(resp.fieldArray(1));
    });
}

void SimilarFilesPanel::showRows(const QCborArray& rows)
{
    if (rows.isEmpty()) {
        showMessage(tr("You don't have any similar files on disk.") + QStringLiteral("\n\n")
            + tr("This compares the name with your own downloads, shared files and "
                 "download history."));
        return;
    }
    auto* tree = new RangeSelect<QTreeWidget>;
    tree->setColumnCount(ColCount);
    tree->setHeaderLabels({tr("Similarity"), tr("File Name"), tr("Size"), tr("Known"), tr("Folder")});
    tree->setRootIsDecorated(false);
    tree->setUniformRowHeights(true);
    tree->setAlternatingRowColors(true);
    tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    for (const QCborValue& v : rows) {
        const QCborMap m = v.toMap();
        const qint64 score = m.value(QLatin1StringView("score")).toInteger();
        const qint64 size = m.value(QLatin1StringView("size")).toInteger();
        const int status = int(m.value(QLatin1StringView("status")).toInteger());
        auto* item = new Item(tree);
        item->setText(ColScore, QStringLiteral("%1%").arg(score));
        item->setData(ColScore, Qt::UserRole, score);
        item->setTextAlignment(ColScore, Qt::AlignRight | Qt::AlignVCenter);
        item->setText(ColName, m.value(QLatin1StringView("name")).toString());
        item->setToolTip(ColName, m.value(QLatin1StringView("hash")).toString());
        item->setText(ColSize, formatByteSize(size));
        item->setData(ColSize, Qt::UserRole, size);
        item->setTextAlignment(ColSize, Qt::AlignRight | Qt::AlignVCenter);
        item->setText(ColStatus, knownTypeString(status));
        if (const QColor c = knownTypeColor(status); c.isValid())
            item->setForeground(ColStatus, c);
        const QString folder = m.value(QLatin1StringView("folder")).toString();
        item->setText(ColFolder, folder);
        item->setToolTip(ColFolder, folder);
    }
    tree->setSortingEnabled(true);
    tree->sortByColumn(ColScore, Qt::DescendingOrder);
    for (int c = 0; c < ColCount; ++c)
        tree->resizeColumnToContents(c);
    tree->header()->setStretchLastSection(true);

    m_status->setText(tr("%n of your files with a similar name. Not a network search.", nullptr,
                         int(rows.size())));
    auto* box = static_cast<QVBoxLayout*>(layout());
    box->setStretchFactor(m_status, 0);
    box->addWidget(tree, 1);
}

void SimilarFilesPanel::showMessage(const QString& text)
{
    if (m_status)
        m_status->setText(text);
}

} // namespace eMule
