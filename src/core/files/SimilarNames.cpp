#include "pch.h"
/// @file SimilarNames.cpp
/// @brief File-name similarity — see SimilarNames.h.

#include "files/SimilarNames.h"

#include <algorithm>

namespace eMule::SimilarNames {

namespace {

using Grams = std::vector<std::uint64_t>;

/// Length of a trailing ".ext" (1-5 alphanumerics) to drop, 0 if none.
qsizetype extensionLength(QStringView name)
{
    const qsizetype dot = name.lastIndexOf(u'.');
    if (dot <= 0)
        return 0;
    const qsizetype len = name.size() - dot;
    if (len < 2 || len > 6)
        return 0;
    for (qsizetype i = dot + 1; i < name.size(); ++i) {
        if (!name.at(i).isLetterOrNumber())
            return 0;
    }
    return len;
}

/// Normalized name into @p out, padded with one space each side: " foo bar "
void normalizeInto(QStringView name, std::vector<char16_t>& out)
{
    out.clear();
    out.push_back(u' ');
    name.chop(extensionLength(name));
    for (const QChar c : name) {
        if (c.isLetterOrNumber())
            out.push_back(c.toLower().unicode());
        else if (out.back() != u' ')
            out.push_back(u' ');
    }
    if (out.back() != u' ')
        out.push_back(u' ');
}

/// Unique trigrams of a padded normalized name, sorted
void gramsOf(const std::vector<char16_t>& s, Grams& out)
{
    out.clear();
    if (s.size() < 3)
        return;
    for (std::size_t i = 0; i + 2 < s.size(); ++i) {
        out.push_back((std::uint64_t(s[i]) << 32) | (std::uint64_t(s[i + 1]) << 16)
                      | std::uint64_t(s[i + 2]));
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

std::size_t common(const Grams& a, const Grams& b)
{
    std::size_t n = 0;
    auto i = a.begin();
    auto j = b.begin();
    while (i != a.end() && j != b.end()) {
        if (*i < *j)
            ++i;
        else if (*j < *i)
            ++j;
        else {
            ++n;
            ++i;
            ++j;
        }
    }
    return n;
}

/// Mean of Dice (both names alike) and containment (the shorter inside the longer):
/// Dice alone loses another episode with other release tags, containment alone
/// rates a one-word name high against anything holding that word.
int combined(std::size_t shared, std::size_t a, std::size_t b)
{
    if (a == 0 || b == 0)
        return 0;
    const double dice = 2.0 * double(shared) / double(a + b);
    const double contained = double(shared) / double(std::min(a, b));
    return int(50.0 * (dice + contained) + 0.5);
}

} // namespace

QString normalize(QStringView name)
{
    std::vector<char16_t> buf;
    normalizeInto(name, buf);
    return QString(reinterpret_cast<const QChar*>(buf.data()), qsizetype(buf.size())).trimmed();
}

int score(QStringView a, QStringView b)
{
    std::vector<char16_t> buf;
    Grams ga;
    Grams gb;
    normalizeInto(a, buf);
    gramsOf(buf, ga);
    normalizeInto(b, buf);
    gramsOf(buf, gb);
    return combined(common(ga, gb), ga.size(), gb.size());
}

std::vector<Match> rank(QStringView query, const std::vector<QString>& names,
                        int minScore, std::size_t maxResults)
{
    std::vector<char16_t> buf;
    Grams q;
    normalizeInto(query, buf);
    gramsOf(buf, q);
    if (q.empty() || maxResults == 0)
        return {};

    std::vector<Match> hits;
    Grams g;
    for (std::size_t i = 0; i < names.size(); ++i) {
        normalizeInto(names[i], buf);
        gramsOf(buf, g);
        const int s = combined(common(q, g), q.size(), g.size());
        if (s >= minScore)
            hits.push_back({i, s});
    }
    const auto better = [](const Match& a, const Match& b) {
        return a.score != b.score ? a.score > b.score : a.index < b.index;
    };
    if (hits.size() > maxResults) {
        std::ranges::partial_sort(hits, hits.begin() + std::ptrdiff_t(maxResults), better);
        hits.resize(maxResults);
    } else {
        std::ranges::sort(hits, better);
    }
    return hits;
}

} // namespace eMule::SimilarNames
