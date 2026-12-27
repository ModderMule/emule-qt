#include "pch.h"
/// @file DownloadCategory.cpp
/// @brief Auto-categorisation — the one rule, shared by both download queues.

#include "prefs/DownloadCategory.h"

#include <QRegularExpression>
#include <QSet>
#include <QStringView>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace eMule {

namespace {

/// A title cut at the separators: [start, end) of each part, trimmed
using TitleParts = QList<std::pair<qsizetype, qsizetype>>;

struct GroupNode {
    QString key;              ///< case-folded part
    int category = -1;
    int first = 0;            ///< a category at or below this node, for the heading's text
    std::vector<std::unique_ptr<GroupNode>> children;
};

TitleParts splitTitle(const QString& title, const QStringList& separators)
{
    TitleParts parts;
    const auto add = [&](qsizetype from, qsizetype to) {
        while (from < to && title.at(from).isSpace())
            ++from;
        while (to > from && title.at(to - 1).isSpace())
            --to;
        if (from < to)
            parts.append({from, to});
    };
    qsizetype from = 0;
    for (qsizetype i = 0; i < title.size();) {
        qsizetype len = 0;   // the longest one here
        for (const QString& sep : separators)
            if (sep.size() > len && QStringView(title).sliced(i).startsWith(sep))
                len = sep.size();
        if (len == 0) {
            ++i;
            continue;
        }
        add(from, i);
        i += len;
        from = i;
    }
    add(from, title.size());
    if (parts.size() < 2)   // "/TV", "TV:" are plain titles
        return {{0, title.size()}};
    return parts;
}

/// @p shown: parts of the title the rows above say, @p level: parts down to @p node's parent
void flattenGroup(const GroupNode& node, const QStringList& titles, const QList<TitleParts>& parts,
                  int depth, int shown, int level, QList<CategoryListRow>& out)
{
    // no category and one entry only: no heading, the entry says it all
    const bool row = node.category >= 0 || node.children.size() > 1;
    if (row) {
        const QString& title = titles.at(node.first);
        const TitleParts& p = parts.at(node.first);
        const qsizetype start = shown == 0 ? 0 : p.at(shown).first;
        const qsizetype end = node.category >= 0 ? title.size() : p.at(level).second;
        out.append({node.category, depth, title.sliced(start, end - start)});
        ++depth;
        shown = level + 1;
    }
    for (const auto& child : node.children)
        flattenGroup(*child, titles, parts, depth, shown, level + 1, out);
}

} // namespace

int matchAutoCategory(const QList<DownloadCategory>& cats, const QString& name)
{
    // Nothing to match against until the user has made a category of their own.
    if (cats.size() < 2 || name.isEmpty())
        return 0;

    // Highest index first, so the most recently added category wins a tie —
    // MFC counts down for the same reason (srchybrid/DownloadQueue.cpp:1246).
    for (int i = static_cast<int>(cats.size()) - 1; i > 0; --i) {
        const QString pattern = cats.at(i).autocat.trimmed();
        if (pattern.isEmpty())
            continue;

        bool matched = false;
        if (cats.at(i).autocatIsRegexp) {
            const QRegularExpression re(pattern, QRegularExpression::CaseInsensitiveOption);
            matched = re.isValid() && re.match(name).hasMatch();
        } else {
            // '|'-separated terms; a term containing * or ? is a wildcard, any
            // other is a plain substring. MFC's loop here is written
            // `if (!cmpExt.IsEmpty()) break;` — inverted, so it bails on the
            // first real term and the non-regexp branch never matches anything
            // (its bFound also survives across outer iterations). Ported as
            // intended rather than as written; the divergence is deliberate and
            // is recorded in docs/categories.local.md.
            for (const QStringView termView : QStringView{pattern}.split(u'|', Qt::SkipEmptyParts)) {
                const QString term = termView.trimmed().toString();
                if (term.isEmpty())
                    continue;

                if (term.contains(u'*') || term.contains(u'?')) {
                    const auto wildcard = QRegularExpression::fromWildcard(
                        term, Qt::CaseInsensitive, QRegularExpression::UnanchoredWildcardConversion);
                    matched = wildcard.match(name).hasMatch();
                } else {
                    matched = name.contains(term, Qt::CaseInsensitive);
                }

                if (matched)
                    break;
            }
        }

        if (matched)
            return i;
    }

    return 0;
}

int remapCategoryIndex(int category, const QHash<uint32, uint32>& oldToNew)
{
    if (category <= 0)
        return 0;   // "All" is never remapped: index 0 always exists
    return static_cast<int>(oldToNew.value(static_cast<uint32>(category), 0));
}

int PendingCategoryRemaps::apply(int category) const
{
    for (const auto& step : steps)
        category = remapCategoryIndex(category, step);
    return category;
}

QStringList uniqueCategoryTitles(const QStringList& titles)
{
    QSet<QString> taken;
    for (const QString& t : titles)
        taken.insert(t.toCaseFolded());   // a suffix never takes a name in use
    QSet<QString> seen;
    QStringList out;
    out.reserve(titles.size());
    for (const QString& t : titles) {
        const QString base = t.isEmpty() ? QStringLiteral("?") : t;
        QString name = base;
        for (int n = 2; seen.contains(name.toCaseFolded()) || (n > 2 && taken.contains(name.toCaseFolded())); ++n)
            name = QStringLiteral("%1 (%2)").arg(base).arg(n);
        seen.insert(name.toCaseFolded());
        out << name;
    }
    return out;
}

QList<CategoryListRow> groupCategoryTitles(const QStringList& titles, const QStringList& separators)
{
    GroupNode root;
    QList<TitleParts> parts;
    for (int i = 0; i < titles.size(); ++i) {
        parts.append(splitTitle(titles.at(i), separators));
        if (i == 0)
            continue;
        const TitleParts own = parts.constLast();
        GroupNode* parent = &root;
        for (qsizetype level = 0; level < own.size(); ++level) {
            const auto [from, to] = own.at(level);
            const QString key = titles.at(i).sliced(from, to - from).toCaseFolded();
            auto it = std::ranges::find(parent->children, key, [](const auto& n) { return n->key; });
            const bool last = level == own.size() - 1;
            if (it != parent->children.end() && last && (*it)->category >= 0) {
                // "TV/Anime" and "TV - Anime": the later one is a row of its own, full title
                parts.last() = {{0, titles.at(i).size()}};
                parent = &root;
                it = root.children.end();
            }
            if (it == parent->children.end()) {
                auto node = std::make_unique<GroupNode>();
                node->key = key;
                node->first = i;
                parent->children.push_back(std::move(node));
                it = std::prev(parent->children.end());
            }
            parent = it->get();
            if (last) {
                parent->category = i;
                parent->first = i;
            }
        }
    }

    QList<CategoryListRow> out;
    for (const auto& node : root.children)
        flattenGroup(*node, titles, parts, 0, 0, 0, out);
    return out;
}

} // namespace eMule
