#pragma once

/// @file RichTextCopy.h
/// @brief Copy a rich-text info page (My Info, Network Information) as HTML,
/// Markdown and plain text. Header-only, like Clipboard.h.

#include "utils/Clipboard.h"

#include <QAction>
#include <QCoreApplication>
#include <QMenu>
#include <QMimeData>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTextFrame>
#include <QTextTable>

#include <algorithm>
#include <functional>
#include <memory>

namespace eMule::RichTextCopy {

enum class Format { All, PlainText, Markdown, Html };

namespace detail {

/// @p text with Markdown's inline specials escaped
inline QString mdEscape(const QString& text)
{
    QString out;
    out.reserve(text.size());
    for (const QChar c : text) {
        if (QStringView(u"\\*_`[]<>|").contains(c))
            out += QLatin1Char('\\');
        out += c;
    }
    return out;
}

/// One fragment piece: bold as **x**, links as [x](href); the piece's outer spaces stay outside
inline QString mdInline(const QString& piece, const QTextCharFormat& fmt)
{
    const qsizetype lead = std::distance(piece.begin(), std::ranges::find_if(piece, [](QChar c) { return !c.isSpace(); }));
    if (lead == piece.size())
        return piece;
    qsizetype end = piece.size();
    while (piece.at(end - 1).isSpace())
        --end;
    QString core = mdEscape(piece.mid(lead, end - lead));
    if (fmt.isAnchor() && !fmt.anchorHref().isEmpty() && !fmt.anchorHref().startsWith(QLatin1Char('#')))
        core = QStringLiteral("[%1](%2)").arg(core, fmt.anchorHref());
    if (fmt.fontWeight() >= QFont::DemiBold)
        core = QStringLiteral("**%1**").arg(core);
    return piece.left(lead) + core + piece.mid(end);
}

/// A block's lines (one per <br>), as Markdown or plain text
inline QStringList blockLines(const QTextBlock& block, bool md)
{
    QStringList lines{QString()};
    for (auto it = block.begin(); !it.atEnd(); ++it) {
        const QTextFragment frag = it.fragment();
        const QStringList pieces = frag.text().split(QChar::LineSeparator);
        for (qsizetype i = 0; i < pieces.size(); ++i) {
            if (i > 0)
                lines.append(QString());
            lines.last() += md ? mdInline(pieces.at(i), frag.charFormat()) : pieces.at(i);
        }
    }
    for (QString& line : lines) {
        // tabs from the source collapse in rich text, but not in the raw fragment text
        line.replace(QLatin1Char('\t'), QLatin1Char(' '));
        line.replace(QChar::Nbsp, QLatin1Char(' '));
        // 4 leading spaces would make a Markdown code block
        if (md) {
            const qsizetype lead = std::distance(line.begin(),
                std::ranges::find_if(line, [](QChar c) { return c != QLatin1Char(' '); }));
            if (lead > 3)
                line.remove(0, lead - 2);
        }
        while (line.endsWith(QLatin1Char(' ')))
            line.chop(1);
    }
    return lines;
}

/// A cell's text on one line
inline QString cellText(const QTextTableCell& cell, bool md)
{
    QStringList parts;
    for (auto it = cell.begin(); !it.atEnd(); ++it) {
        if (const QTextBlock block = it.currentBlock(); block.isValid())
            parts += blockLines(block, md);
    }
    parts.removeAll(QString());
    return parts.join(QLatin1Char(' ')).trimmed();
}

/// GitHub table with an empty header row (the info tables have none); plain text: aligned columns
inline QString tableText(const QTextTable* table, bool md)
{
    QList<QStringList> rows;
    QList<qsizetype> widths(table->columns(), 0);
    for (int r = 0; r < table->rows(); ++r) {
        QStringList row;
        for (int c = 0; c < table->columns(); ++c) {
            row += cellText(table->cellAt(r, c), md);
            widths[c] = std::max(widths[c], row.last().size());
        }
        rows += row;
    }
    QStringList out;
    if (md) {
        out += QStringLiteral("|%1").arg(QStringLiteral(" |").repeated(table->columns()));
        out += QStringLiteral("|%1").arg(QStringLiteral("---|").repeated(table->columns()));
        for (const QStringList& row : rows)
            out += QStringLiteral("| %1 |").arg(row.join(QStringLiteral(" | ")));
    } else {
        for (const QStringList& row : rows) {
            QString line;
            for (qsizetype c = 0; c < row.size(); ++c)
                line += c + 1 < row.size() ? row.at(c).leftJustified(widths.at(c) + 2) : row.at(c);
            out += line.trimmed().isEmpty() ? QString() : line;
        }
        out.removeAll(QString());
    }
    return out.join(QLatin1Char('\n'));
}

/// The page as Markdown (@p md) or plain text: paragraphs and tables in document order
inline QString convert(const QString& html, bool md)
{
    QTextDocument doc;
    doc.setHtml(html);
    QStringList chunks;   // paragraphs, tables
    for (auto it = doc.rootFrame()->begin(); !it.atEnd(); ++it) {
        if (const auto* table = qobject_cast<QTextTable*>(it.currentFrame())) {
            chunks += tableText(table, md);
            continue;
        }
        const QTextBlock block = it.currentBlock();
        if (!block.isValid())
            continue;
        // empty lines (<br><br>) split paragraphs; Markdown joins the rest with hard breaks
        QStringList para;
        const auto flush = [&] {
            if (!para.isEmpty())
                chunks += para.join(md ? QStringLiteral("\\\n") : QStringLiteral("\n"));
            para.clear();
        };
        for (const QString& line : blockLines(block, md)) {
            if (QString(line).remove(QChar::Nbsp).trimmed().isEmpty())
                flush();
            else
                para += line;
        }
        flush();
    }
    return chunks.join(QStringLiteral("\n\n")) + QLatin1Char('\n');
}

} // namespace detail

/// @p html as plain text: tables in aligned columns, sections split by empty lines
[[nodiscard]] inline QString plainText(const QString& html) { return detail::convert(html, false); }

/// @p html as GitHub-flavoured Markdown: bold, links, tables and line breaks kept; colours lost
[[nodiscard]] inline QString markdown(const QString& html) { return detail::convert(html, true); }

/// Puts @p html on the clipboard. All: text/html + text/markdown + text/plain in one go,
/// so the target app picks what it can paste. The others as plain text only.
inline void copy(const QString& html, Format format)
{
    auto* data = new QMimeData;
    switch (format) {
    case Format::All: {
        data->setHtml(html);
        data->setData(QStringLiteral("text/markdown"), markdown(html).toUtf8());
        data->setText(plainText(html));
        break;
    }
    case Format::PlainText: data->setText(plainText(html)); break;
    case Format::Markdown:  data->setText(markdown(html)); break;
    case Format::Html:      data->setText(html); break;
    }
    Clipboard::setMimeData(data);
}

/// "Copy Info" + "Copy Info As" submenu into @p menu; @p html is read when clicked.
inline void addActions(QMenu* menu, const std::function<QString()>& html)
{
    menu->addAction(QCoreApplication::translate("RichTextCopy", "Copy Info"), menu, [html] { copy(html(), Format::All); });
    QMenu* as = menu->addMenu(QCoreApplication::translate("RichTextCopy", "Copy Info As"));
    as->addAction(QCoreApplication::translate("RichTextCopy", "Plain Text"), as, [html] { copy(html(), Format::PlainText); });
    as->addAction(QCoreApplication::translate("RichTextCopy", "Markdown"), as, [html] { copy(html(), Format::Markdown); });
    as->addAction(QCoreApplication::translate("RichTextCopy", "HTML"), as, [html] { copy(html(), Format::Html); });
}

/// @p view's standard context menu plus the copy actions.
inline void install(QTextBrowser* view, std::function<QString()> html)
{
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(view, &QWidget::customContextMenuRequested, view,
                     [view, html = std::move(html)](const QPoint& pos) {
        // null when not selectable and no link under pos
        std::unique_ptr<QMenu> menu(view->createStandardContextMenu(pos));
        if (!menu)
            menu = std::make_unique<QMenu>(view);
        else
            menu->addSeparator();
        addActions(menu.get(), html);
        menu->exec(view->viewport()->mapToGlobal(pos));
    });
}

} // namespace eMule::RichTextCopy
