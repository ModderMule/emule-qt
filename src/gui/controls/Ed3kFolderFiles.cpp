#include "pch.h"
/// @file Ed3kFolderFiles.cpp
/// @brief The files of an ed3k folder as a tree — implementation.

#include "controls/Ed3kFolderFiles.h"

#include "app/IpcClient.h"
#include "controls/TorrentFileTree.h"
#include "dialogs/Ed3kSetsDialog.h"
#include "utils/ArgStr.h"
#include "utils/StringUtils.h"

#include <QCborArray>
#include <QCborMap>
#include <QHeaderView>
#include <QLabel>
#include <QPointer>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

namespace {
enum Column { ColName, ColSize, ColDone, ColState };
} // namespace

Ed3kFolderFiles::Ed3kFolderFiles(bool progress, QWidget* parent)
    : QWidget(parent)
    , m_progress(progress)
{
    auto* box = new QVBoxLayout(this);
    m_info = new QLabel(this);
    m_info->setWordWrap(true);
    box->addWidget(m_info);
    m_tree = new QTreeWidget(this);
    QStringList headers{tr("File Name"), tr("Size")};
    if (progress)
        headers << tr("Completed") << tr("Status");
    m_tree->setHeaderLabels(headers);
    m_tree->setUniformRowHeights(true);
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setSectionResizeMode(ColName, QHeaderView::Stretch);
    for (int c = ColSize; c < headers.size(); ++c)
        m_tree->header()->setSectionResizeMode(c, QHeaderView::ResizeToContents);
    box->addWidget(m_tree, 1);
}

void Ed3kFolderFiles::setFiles(const QCborArray& files)
{
    QStringList paths;
    qint64 total = 0;
    for (const auto& v : files) {
        const QCborMap f = v.toMap();
        paths << f.value(QStringLiteral("path")).toString();
        total += f.value(QStringLiteral("size")).toInteger();
    }
    if (files.isEmpty()) {
        showNote(tr("This folder has no files."));
        return;
    }
    m_info->setText(tr("%n file(s), %1", nullptr, int(files.size())).arg(formatByteSize(total)));
    if (paths != m_shown) {
        m_tree->setSortingEnabled(false);
        (void)TorrentFileTree::fill(m_tree, files, ColName, ColSize);
        m_tree->sortByColumn(ColName, Qt::AscendingOrder);
        m_tree->setSortingEnabled(true);
        if (files.size() <= 200)
            m_tree->expandAll();
        else
            m_tree->expandToDepth(0);
        m_shown = paths;
    }
    if (!m_progress)
        return;
    // only these cells move: never a reason to sort every row
    m_tree->setSortingEnabled(false);
    for (QTreeWidgetItemIterator it(m_tree); *it; ++it) {
        const int index = (*it)->data(ColName, TorrentFileTree::kFileIndexRole).toInt();
        if (index < 0 || index >= files.size())
            continue;
        const QCborMap f = files.at(index).toMap();
        const qint64 size = f.value(QStringLiteral("size")).toInteger();
        const qint64 done = std::min(size, f.value(QStringLiteral("done")).toInteger());
        (*it)->setText(ColDone, size > 0 ? QStringLiteral("%1%").arg(100.0 * double(done) / double(size), 0, 'f', 1) : QString());
        (*it)->setText(ColState, f.value(QStringLiteral("skipped")).toBool()
                                     ? tr("Not downloaded")
                                     : Ed3kSetsDialog::memberStateText(int(f.value(QStringLiteral("state")).toInteger())));
    }
    m_tree->setSortingEnabled(true);
}

void Ed3kFolderFiles::showNote(const QString& text)
{
    m_info->setText(text);
    m_tree->clear();
    m_shown.clear();
}

void Ed3kFolderFiles::fetch(IpcClient* ipc, const QString& root, qint64 size)
{
    if (m_asked)
        return;
    if (!ipc || !ipc->isConnected()) {
        showNote(tr("Not connected to the eMule core."));
        return;
    }
    m_asked = true;
    showNote(tr("Reading the file list…"));
    ipc->requestEd3kFolderFiles(root, size, [self = QPointer(this)](const Ipc::IpcMessage& reply) {
        if (!self)
            return;
        const QCborMap m = reply.fieldMap(1);
        if (reply.type() == Ipc::IpcMsgType::Result && reply.fieldBool(0)) {
            self->setFiles(m.value(QStringLiteral("files")).toArray());
            return;
        }
        const QString why = m.value(QStringLiteral("error")).toString();
        self->showNote(why.isEmpty() ? tr("The list of files was not found.") : why);
        self->m_asked = false;   // again with the next visit
    });
}

QCborArray Ed3kFolderFiles::filesOf(const QCborArray& members)
{
    QCborArray files;
    for (qint64 n = 0; n < members.size(); ++n) {
        QCborMap f = members.at(n).toMap();
        f.insert(QStringLiteral("index"), n);
        files.append(f);
    }
    return files;
}

} // namespace eMule
