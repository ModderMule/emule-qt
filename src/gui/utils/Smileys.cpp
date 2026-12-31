#include "pch.h"
/// @file Smileys.cpp
/// @brief Chat smileys — implementation.

#include "utils/Smileys.h"

#include "app/SkinIcons.h"

#include <QStringView>
#include <QUrl>

namespace eMule::Smileys {

namespace {

constexpr char16_t kPlaceholderBase = 0xE000;   // Unicode private use area

bool isPlaceholder(QChar c)
{
    return c.unicode() >= kPlaceholderBase && c.unicode() < kPlaceholderBase + SmileyCodes::all().size();
}

} // namespace

std::span<const Smiley> picker()
{
    return SmileyCodes::picker();
}

QString protect(const QString& raw)
{
    QString text = raw;
    text.removeIf(isPlaceholder);

    QString out;
    out.reserve(text.size());
    for (qsizetype i = 0; i < text.size();) {
        const int code = SmileyCodes::match(text, i);
        if (code < 0) {
            out += text[i++];
            continue;
        }
        out += QChar(static_cast<char16_t>(kPlaceholderBase + code));
        i += QLatin1StringView(SmileyCodes::all()[code].code).size();
    }
    return out;
}

bool startsWithCode(const QString& raw)
{
    const QString text = protect(raw);
    return !text.isEmpty() && isPlaceholder(text.front());
}

bool endsWithCode(const QString& raw)
{
    const QString text = protect(raw);
    return !text.isEmpty() && isPlaceholder(text.back());
}

QString expand(const QString& html)
{
    QString out;
    out.reserve(html.size());
    for (const QChar c : html) {
        if (!isPlaceholder(c)) {
            out += c;
            continue;
        }
        // a skin profile's [Icons] SMILEY_* overrides the built-in art
        const auto name = QLatin1StringView(SmileyCodes::all()[c.unicode() - kPlaceholderBase].icon);
        const QString skinned = SkinIcons::instance().file(QStringLiteral(":/smileys/%1.ico").arg(name));
        const QString src = skinned.isEmpty() ? QStringLiteral("qrc:/smileys/%1.ico").arg(name)
                                              : QUrl::fromLocalFile(skinned).toString().toHtmlEscaped();
        out += QStringLiteral("<img src=\"%1\" width=\"16\" height=\"16\">").arg(src);
    }
    return out;
}

QString render(const QString& raw)
{
    return expand(protect(raw).toHtmlEscaped());
}

} // namespace eMule::Smileys
