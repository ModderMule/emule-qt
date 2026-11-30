#include "pch.h"

/// @file ArchivePreviewPage.cpp
/// @brief The Archive Preview tab of a torrent or a Usenet release.

#include "dialogs/ArchivePreviewPage.h"

#include "dialogs/ArchivePreviewLoader.h"
#include "dialogs/ArchivePreviewPanel.h"

#include <QCborMap>
#include <QComboBox>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>

namespace eMule {

ArchivePreviewPage::ArchivePreviewPage(IpcClient* ipc, const QString& kind, QWidget* parent)
    : QWidget(parent)
    , m_kind(kind)
{
    auto* layout = new QVBoxLayout(this);
    m_files = new QComboBox(this);
    m_files->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    layout->addWidget(m_files);
    m_panel = new ArchivePreviewPanel(this);
    m_loader = new ArchivePreviewLoader(m_panel, ipc);
    layout->addWidget(m_panel, 1);
    connect(m_files, &QComboBox::currentIndexChanged, this, [this] {
        m_wanted = m_files->currentData().toInt();
        pick();
        m_loader->load();
    });
}

void ArchivePreviewPage::setSubject(const QString& id)
{
    if (id == m_id)
        return;
    m_id = id;
    m_wanted = -1;
    {
        const QSignalBlocker block(m_files);
        m_files->clear();
    }
    m_panel->setFile({}, 0);
    pick();
}

void ArchivePreviewPage::setFiles(const QList<std::pair<QString, int>>& files)
{
    bool same = files.size() == m_files->count();
    for (int i = 0; same && i < files.size(); ++i)
        same = m_files->itemData(i).toInt() == files.at(i).second && m_files->itemText(i) == files.at(i).first;
    if (same)
        return;
    {
        const QSignalBlocker block(m_files);
        const int wanted = m_wanted >= 0 ? m_wanted : m_files->currentData().toInt();
        m_files->clear();
        for (const auto& [name, index] : files)
            m_files->addItem(name, index);
        m_files->setCurrentIndex(files.isEmpty() ? -1 : std::max(0, m_files->findData(wanted)));
    }
    pick();
}

bool ArchivePreviewPage::hasFiles() const
{
    return m_files->count() > 0 || m_wanted >= 0;
}

void ArchivePreviewPage::showFile(int fileIndex)
{
    m_wanted = fileIndex;
    if (const int at = m_files->findData(fileIndex); at >= 0) {
        const QSignalBlocker block(m_files);
        m_files->setCurrentIndex(at);
    }
    pick();
    if (currentIndex() >= 0)
        m_loader->load();
}

void ArchivePreviewPage::activate()
{
    if (currentIndex() >= 0)
        m_loader->activate();
}

void ArchivePreviewPage::setPreview(const QCborMap& preview)
{
    m_loader->apply(preview);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void ArchivePreviewPage::pick()
{
    const int index = currentIndex();
    m_loader->setSubject(m_kind, index < 0 ? QString() : m_id, index);
}

int ArchivePreviewPage::currentIndex() const
{
    if (m_wanted >= 0)
        return m_wanted;
    return m_files->count() > 0 ? m_files->currentData().toInt() : -1;
}

} // namespace eMule
