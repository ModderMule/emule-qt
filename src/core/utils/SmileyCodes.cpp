/// @file SmileyCodes.cpp
/// @brief Chat smiley codes — implementation.

#include "utils/SmileyCodes.h"

#include <QLatin1StringView>

#include <algorithm>
#include <iterator>

namespace eMule::SmileyCodes {

namespace {

constexpr Code kPicker[] = {
    { ":-)",     "Smiley_Smile"    },
    { ":-))",    "Smiley_Happy"    },
    { ":-D",     "Smiley_Laugh"    },
    { ";-)",     "Smiley_Wink"     },
    { ":-P",     "Smiley_Tongue"   },
    { "=-)",     "Smiley_Interest" },
    { ":-(",     "Smiley_Sad"      },
    { ":'(",     "Smiley_Cry"      },
    { ":-|",     "Smiley_Disgust"  },
    { ":-O",     "Smiley_omg"      },
    { ":-/",     "Smiley_Skeptic"  },
    { ":-*",     "Smiley_Love"     },
    { ":-]",     "Smiley_smileq"   },
    { ":-[",     "Smiley_sadq"     },
    { ":ph34r:", "Smiley_Ph34r"    },
    { ">_>",     "Smiley_lookside" },
    { ":-X",     "Smiley_Sealed"   },
};

/// Every code the renderer knows, in MFC's order (HTRichEditCtrl.cpp:1019-1103). The
/// first match wins; the boundary rule makes ":)" and ":))" unambiguous.
constexpr Code kAliases[] = {
    { ":)", "Smiley_Smile" }, { ":-)", "Smiley_Smile" },
    { ":]", "Smiley_smileq" }, { ":-]", "Smiley_smileq" },
    { ":))", "Smiley_Happy" }, { ":)))", "Smiley_Happy" }, { ":-))", "Smiley_Happy" },
    { ":-)))", "Smiley_Happy" }, { "^_^", "Smiley_Happy" }, { "(^.^)", "Smiley_Happy" },
    { ";)", "Smiley_Wink" }, { ";-)", "Smiley_Wink" },
    { ":D", "Smiley_Laugh" }, { ":-D", "Smiley_Laugh" }, { "lol", "Smiley_Laugh" },
    { "LOL", "Smiley_Laugh" }, { ":lol:", "Smiley_Laugh" }, { ":LOL:", "Smiley_Laugh" },
    { "*lol*", "Smiley_Laugh" }, { "*LOL*", "Smiley_Laugh" },
    { "=)", "Smiley_Interest" }, { "=-)", "Smiley_Interest" },
    { ":/", "Smiley_Skeptic" }, { ":-/", "Smiley_Skeptic" }, { ":\\", "Smiley_Skeptic" },
    { ":-\\", "Smiley_Skeptic" },
    { "<.<", "Smiley_lookside" }, { "<_<", "Smiley_lookside" }, { ">.>", "Smiley_lookside" },
    { ">_>", "Smiley_lookside" },
    { ":P", "Smiley_Tongue" }, { ":-P", "Smiley_Tongue" }, { ":p", "Smiley_Tongue" },
    { ":-p", "Smiley_Tongue" },
    { ":-x", "Smiley_Sealed" }, { ":-X", "Smiley_Sealed" },
    { ":-|", "Smiley_Disgust" },
    { ":(", "Smiley_Sad" }, { ":-(", "Smiley_Sad" },
    { ":[", "Smiley_sadq" }, { ":-[", "Smiley_sadq" },
    { ":cry:", "Smiley_Cry" }, { ":'-(", "Smiley_Cry" }, { ":~-(", "Smiley_Cry" },
    { ":~(~~~", "Smiley_Cry" }, { ":~(~~", "Smiley_Cry" }, { ":~(~", "Smiley_Cry" },
    { ":,(", "Smiley_Cry" }, { ";(", "Smiley_Cry" }, { ";-(", "Smiley_Cry" },
    { "&.(..", "Smiley_Cry" }, { ":'(", "Smiley_Cry" }, { ":,-(", "Smiley_Cry" },
    { ":o", "Smiley_omg" }, { ":O", "Smiley_omg" }, { ":-o", "Smiley_omg" },
    { ":-O", "Smiley_omg" },
    { ":love:", "Smiley_Love" }, { "(*_*)", "Smiley_Love" }, { "<*_*>", "Smiley_Love" },
    { ":kiss:", "Smiley_Love" }, { ":-*", "Smiley_Love" },
    { "-_-", "Smiley_Ph34r" }, { ":ph34r:", "Smiley_Ph34r" },
};

struct Emoji {
    const char* icon;
    const char16_t* emoji;
};

/// Emoji 11 and older only: newer ones are boxes on older phones (no ninja for Ph34r)
constexpr Emoji kEmoji[] = {
    { "Smiley_Smile", u"🙂" },    { "Smiley_Happy", u"😊" },   { "Smiley_Laugh", u"😄" },
    { "Smiley_Wink", u"😉" },     { "Smiley_Tongue", u"😛" },  { "Smiley_Interest", u"😃" },
    { "Smiley_Sad", u"🙁" },      { "Smiley_Cry", u"😢" },     { "Smiley_Disgust", u"😐" },
    { "Smiley_omg", u"😮" },      { "Smiley_Skeptic", u"😕" }, { "Smiley_Love", u"😍" },
    { "Smiley_smileq", u"😀" },   { "Smiley_sadq", u"😟" },    { "Smiley_Ph34r", u"😑" },
    { "Smiley_lookside", u"😒" }, { "Smiley_Sealed", u"🤐" },
};

bool isBreak(QChar c)
{
    return c == u' ' || c == u'\r' || c == u'\n';
}

bool sameChar(QChar typed, QLatin1Char code)
{
    return typed == code || (code == QLatin1Char('\'') && typed == QChar(u'\u2019'));
}

} // namespace

std::span<const Code> picker()
{
    return kPicker;
}

std::span<const Code> all()
{
    return kAliases;
}

int match(QStringView text, qsizetype at)
{
    if (at < 0 || at >= text.size() || (at > 0 && !isBreak(text[at - 1]) && text[at - 1] != u'.'))
        return -1;
    for (std::size_t i = 0; i < std::size(kAliases); ++i) {
        const QLatin1StringView code(kAliases[i].code);
        const qsizetype end = at + code.size();
        if (end > text.size() || (end < text.size() && !isBreak(text[end])))
            continue;
        qsizetype n = 0;
        while (n < code.size() && sameChar(text[at + n], code[n]))
            ++n;
        if (n == code.size())
            return static_cast<int>(i);
    }
    return -1;
}

QString toEmoji(const QString& text)
{
    QString out;
    out.reserve(text.size());
    for (qsizetype i = 0; i < text.size();) {
        const int hit = match(text, i);
        if (hit < 0) {
            out += text[i++];
            continue;
        }
        const QLatin1StringView icon(kAliases[hit].icon);
        const auto it = std::ranges::find_if(kEmoji, [&](const Emoji& e) { return icon == QLatin1StringView(e.icon); });
        const QLatin1StringView code(kAliases[hit].code);
        if (it != std::end(kEmoji))
            out += QStringView(it->emoji);
        else
            out += QStringView(text).sliced(i, code.size());
        i += code.size();
    }
    return out;
}

} // namespace eMule::SmileyCodes
