#pragma once

/// @file ApiRowFilter.h
/// @brief "query", "state" and "category" of the download lists: one meaning for every network.

#include "prefs/Preferences.h"
#include "webserver/ApiOpBuilder.h"

#include <QRegularExpression>

#include <algorithm>
#include <optional>

namespace eMule::api {

/// What the filter looks at in a row.
struct RowState {
    QString name;
    qint64 category = 0;
    qint64 speed = 0;
    bool paused = false;
    bool complete = false;
    bool failed = false;
};

[[nodiscard]] inline Param queryParam()
{
    return queryStr(build::s("query"), build::s("Only names with all these words.")).range(0, 255);
}

[[nodiscard]] inline Param stateParam()
{
    using build::s;
    return queryStr(s("state"), s("downloading: bytes arrive now.")).oneOf(
        {s("downloading"), s("paused"), s("complete"), s("incomplete"), s("failed")});
}

[[nodiscard]] inline Param categoryParam()
{
    return queryInt(build::s("category"), build::s("Only this category.")).atLeast(0);
}

/// False: "category" names none; the caller answers 400 before it changes anything.
[[nodiscard]] inline bool categoryFits(const Call& c)
{
    return !c.has(QLatin1StringView("category"))
           || c.integer(QLatin1StringView("category")) < static_cast<qint64>(thePrefs.categoryCount());
}

class RowFilter {
public:
    /// @p withCategory false: the list has a "category" of its own (0 = all).
    explicit RowFilter(const Call& c, bool withCategory = true)
        : m_state(c.str(QLatin1StringView("state")))
    {
        static const QRegularExpression blanks(QStringLiteral("\\s+"));
        m_words = c.str(QLatin1StringView("query")).split(blanks, Qt::SkipEmptyParts);
        if (withCategory && c.has(QLatin1StringView("category")))
            m_category = c.integer(QLatin1StringView("category"));
    }

    [[nodiscard]] bool active() const { return !m_words.isEmpty() || !m_state.isEmpty() || m_category; }

    [[nodiscard]] bool matchesName(const QString& name) const
    {
        return std::ranges::all_of(m_words, [&name](const QString& w) { return name.contains(w, Qt::CaseInsensitive); });
    }

    [[nodiscard]] bool matches(const RowState& r) const
    {
        if (m_category && r.category != *m_category)
            return false;
        const bool state = m_state.isEmpty()
            || (m_state == u"downloading" && r.speed > 0 && !r.complete)
            || (m_state == u"paused" && r.paused)
            || (m_state == u"complete" && r.complete)
            || (m_state == u"incomplete" && !r.complete)
            || (m_state == u"failed" && r.failed);
        return state && matchesName(r.name);
    }

private:
    QStringList m_words;
    QString m_state;
    std::optional<qint64> m_category;
};

} // namespace eMule::api
