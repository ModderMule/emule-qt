#pragma once

/// @file LinkDrop.h
/// @brief eD2K, ed3k and magnet links, and .emulecollection files, in a drop.
///
/// A link dragged out of a browser or a text editor carries no file, only text: HTML, a
/// URL list or plain text. Pure mime inspection, so it is testable on its own.

#include <QString>
#include <QStringList>

class QMimeData;

namespace eMule::gui {

/// The local .emulecollection files of a drop that exist; empty: the drop is not ours.
[[nodiscard]] QStringList collectionDropFiles(const QMimeData* mime);

/// The links of a drop, in order, duplicates dropped: HTML anchors first, else the URL
/// list, else the text (MFC CMainFrameDropTarget::PasteHTML/PasteText), else .url files.
/// One entry a link, but several eD2K links on one text line stay one entry (names hold
/// spaces; Ed2kLinkImporter cuts them). emule-qt.org/open/# web links come unwrapped.
[[nodiscard]] QStringList linkDropLinks(const QMimeData* mime);

} // namespace eMule::gui
