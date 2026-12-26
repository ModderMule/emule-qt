/// @file SearchMerge.cpp
/// @brief One file on several networks as one search row — implementation.

#include "SearchMerge.h"

#include "CandidateName.h"

#include <QHash>
#include <QMultiHash>

#include <algorithm>

namespace eMule {

std::vector<int> mergeSearchRows(const std::vector<SearchMergeRow>& rows, bool withEd2k, bool withTorrents)
{
    using Kind = SearchMergeRow::Kind;
    std::vector<int> into(rows.size(), -1);
    const auto alike = [](const SearchMergeRow& e, const SearchMergeRow& t) {
        return candidateNameMatches(e.name, t.name)
            || std::ranges::any_of(e.otherNames, [&t](const QString& n) { return candidateNameMatches(n, t.name); });
    };
    // targets by size: ed3k rows first (a torrent like both goes into the ed3k row)
    QMultiHash<std::int64_t, std::size_t> ed3kBySize, ed2kBySize;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const SearchMergeRow& e = rows[i];
        if (!e.target || e.size < static_cast<std::int64_t>(kCandidateMinSize))
            continue;
        if (e.kind == Kind::Ed3k)
            ed3kBySize.insert(e.size, i);
        else if (e.kind == Kind::Ed2k)
            ed2kBySize.insert(e.size, i);
    }
    const auto mergeInto = [&](const QMultiHash<std::int64_t, std::size_t>& targets, std::size_t t, bool unknownMd4Only) {
        for (auto it = targets.constFind(rows[t].size); it != targets.cend() && it.key() == rows[t].size; ++it) {
            const std::size_t e = it.value();
            if ((!unknownMd4Only || rows[e].md4.isEmpty()) && into[e] < 0 && alike(rows[e], rows[t])) {
                into[t] = static_cast<int>(e);
                return true;
            }
        }
        return false;
    };
    // eD2K rows into ed3k rows of their MD4, whatever the name; else into one whose MD4 is
    // unknown (another known one is another file)
    if (withEd2k) {
        QHash<QString, std::size_t> ed3kByMd4;
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (rows[i].kind == Kind::Ed3k && !rows[i].md4.isEmpty())
                ed3kByMd4.insert(rows[i].md4.toUpper(), i);
        if (!ed3kByMd4.isEmpty())
            for (std::size_t t = 0; t < rows.size(); ++t) {
                if (rows[t].kind != Kind::Ed2k)
                    continue;
                const auto it = ed3kByMd4.constFind(rows[t].md4.toUpper());
                if (it != ed3kByMd4.cend() && rows[it.value()].size == rows[t].size)
                    into[t] = static_cast<int>(it.value());
            }
        if (!ed3kBySize.isEmpty())
            for (auto it = ed2kBySize.cbegin(); it != ed2kBySize.cend(); ++it)
                if (into[it.value()] < 0)
                    (void)mergeInto(ed3kBySize, it.value(), true);
    }
    if (withTorrents && !(ed3kBySize.isEmpty() && ed2kBySize.isEmpty()))
        for (std::size_t t = 0; t < rows.size(); ++t)
            if (rows[t].kind == Kind::Torrent && rows[t].size > 0 && !mergeInto(ed3kBySize, t, false))
                (void)mergeInto(ed2kBySize, t, false);
    return into;
}

} // namespace eMule
