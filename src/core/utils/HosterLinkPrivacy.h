#pragma once

/// @file HosterLinkPrivacy.h
/// @brief Whether a hoster link may carry its owner's login or session (proxy.md §12): such a link
/// ties a proxy's account to the user at the hoster, so it is not sent without asking.

#include <QString>
#include <QUrl>
#include <QUrlQuery>

#include <array>

namespace eMule {

/// User info, or a query field that looks like a login, a session or a token.
[[nodiscard]] inline bool linkLooksPrivate(const QString& link)
{
    const QUrl u(link.trimmed());
    if (!u.userInfo().isEmpty())
        return true;
    static constexpr std::array kWords{"sess", "sessid", "session", "sid", "token", "auth", "login", "user", "pass", "pwd", "apikey", "api_key",
                                       "cookie", "secret", "signature", "email", "account", "ref", "aff"};
    const auto items = QUrlQuery(u).queryItems();
    for (const auto& [key, value] : items) {
        const QString k = key.toLower();
        for (const char* w : kWords) {
            const QLatin1StringView word(w);
            // short words only as the whole name: "ref" yes, "preface" no
            if (word.size() <= 4 ? k == word : k.contains(word))
                return true;
        }
    }
    return false;
}

} // namespace eMule
