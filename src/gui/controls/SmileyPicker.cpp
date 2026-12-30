#include "pch.h"
/// @file SmileyPicker.cpp
/// @brief Smiley pop-up — implementation.

#include "controls/SmileyPicker.h"

#include "app/SkinIcons.h"
#include "app/UiState.h"
#include "utils/Smileys.h"

#include <QFontMetrics>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionToolButton>
#include <QStylePainter>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <iterator>

namespace eMule {

namespace {

constexpr int kColumns = 9;
constexpr int kButtonSize = 28;
constexpr int kGlyphMargin = 2;
constexpr int kEmojiPixelSize = 20;
constexpr int kSpacing = 2;
constexpr int kEmojiViewHeight = 240;

struct EmojiGroup {
    const char* title;
    const char16_t* emoji;   ///< space separated
};

// Emoji 11 and older only: newer ones are boxes on Windows 10 and older Linux fonts
constexpr EmojiGroup kEmojiGroups[] = {
    { QT_TRANSLATE_NOOP("eMule::SmileyPicker", "Faces"),
      u"😀 😃 😄 😁 😆 😅 😂 🤣 😊 😇 🙂 🙃 😉 😌 😍 🥰 😘 😗 😙 😚 😋 😛 😝 😜 🤪 🤨 🧐 🤓 😎 🤩 "
      u"🥳 😏 😒 😞 😔 😟 😕 🙁 😣 😖 😫 😩 🥺 😢 😭 😤 😠 😡 🤬 🤯 😳 🥵 🥶 😱 😨 😰 😥 😓 🤗 🤔 "
      u"🤭 🤫 🤥 😶 😐 😑 😬 🙄 😯 😦 😧 😮 😲 😴 🤤 😪 😵 🤐 🥴 🤢 🤮 🤧 😷 🤒 🤕 🤑 🤠 😈 👿 🤡 "
      u"💩 👻 💀 👽 🤖 🎃 😺 😹 🙈 🙉 🙊" },
    { QT_TRANSLATE_NOOP("eMule::SmileyPicker", "Gestures"),
      u"👍 👎 👌 ✌️ 🤞 🤘 🤙 👈 👉 👆 👇 ☝️ ✋ 👋 👏 🙌 👐 🤲 🙏 🤝 💪 👊 ✊ 🤛 🤜 🖕 ✍️ 👀 🤦 🤷" },
    { QT_TRANSLATE_NOOP("eMule::SmileyPicker", "Hearts"),
      u"❤️ 🧡 💛 💚 💙 💜 🖤 💔 ❣️ 💕 💞 💓 💗 💖 💘 💝 💋 💯" },
    { QT_TRANSLATE_NOOP("eMule::SmileyPicker", "Objects"),
      u"🎉 🎂 🎁 🏆 🔥 ⭐ ✨ ⚡ ☀️ 🌙 🌈 ❄️ 🌹 🍀 🐴 🐱 🐶 🍺 🍻 🍷 ☕ 🍕 🍔 🍿 🎬 🎵 🎧 🎮 📷 📺 "
      u"💻 💾 💿 📁 📎 🔍 🔒 🔑 🔗 💡 ⏳ ⏰ 💰 🚀 ✅ ❌ ❓ ❗ ⚠️ 💤" },
};

QStringList emojiOf(const EmojiGroup& group)
{
    return QString::fromUtf16(group.emoji).split(u' ', Qt::SkipEmptyParts);
}

QStringList classicCodes()
{
    QStringList codes;
    for (const Smileys::Smiley& smiley : Smileys::picker())
        codes << QString::fromLatin1(smiley.code);
    return codes;
}

/// The icon of a classic code; null for an emoji.
QIcon classicIcon(const QString& code)
{
    const auto all = Smileys::picker();
    const auto it = std::ranges::find_if(all, [&](const Smileys::Smiley& s) {
        return code == QLatin1StringView(s.code);
    });
    return it == all.end() ? QIcon()
                           : skinIcon(QStringLiteral(":/smileys/%1.ico").arg(QLatin1StringView(it->icon)));
}

/// Draws the emoji itself, scaled to fit: as button text the Windows styles elide it to
/// "..." where the glyph is wider than the button (Segoe UI Emoji).
class EmojiButton : public QToolButton {
public:
    EmojiButton(const QString& emoji, QWidget* parent)
        : QToolButton(parent)
        , m_emoji(emoji)
    {
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QStylePainter painter(this);
        QStyleOptionToolButton opt;
        initStyleOption(&opt);
        painter.drawComplexControl(QStyle::CC_ToolButton, opt);   // no text, no icon: the frame only

        QFont glyphFont = font();
        glyphFont.setPixelSize(kEmojiPixelSize);
        const int room = width() - 2 * kGlyphMargin;
        if (const int wide = QFontMetrics(glyphFont, this).horizontalAdvance(m_emoji); wide > room)
            glyphFont.setPixelSize(std::max(1, kEmojiPixelSize * room / wide));
        painter.setFont(glyphFont);
        painter.setPen(opt.palette.color(QPalette::ButtonText));
        painter.drawText(rect(), Qt::AlignCenter | Qt::TextDontClip, m_emoji);
    }

private:
    QString m_emoji;
};

} // namespace

void SmileyPicker::open(QToolButton* anchor, QLineEdit* input, Emoji emoji)
{
    auto* picker = new SmileyPicker(input, emoji, anchor);
    picker->setAttribute(Qt::WA_DeleteOnClose);
    picker->popup(anchor->mapToGlobal(QPoint(0, -picker->sizeHint().height())));
}

SmileyPicker::SmileyPicker(QLineEdit* input, Emoji emoji, QWidget* parent)
    : QMenu(parent)
    , m_input(input)
{
    auto* content = new QWidget(this);
    auto* layout = new QVBoxLayout(content);
    layout->setSpacing(kSpacing);
    layout->setContentsMargins(4, 4, 4, 4);

    const QStringList classics = classicCodes();
    QStringList offered = classics;
    if (emoji == Emoji::Offer) {
        for (const EmojiGroup& group : kEmojiGroups)
            offered += emojiOf(group);
    }

    // uistate.yml can hold anything: only what the picker offers itself
    QStringList recent = theUiState.recentSmileys();
    recent.removeIf([&](const QString& code) { return !offered.contains(code); });
    if (!recent.isEmpty())
        addSection(content, tr("Recently used"), recent.first(std::min<qsizetype>(recent.size(), kColumns)));
    addSection(content, tr("Smileys"), classics);

    if (emoji == Emoji::Offer) {
        auto* scroll = new QScrollArea(content);
        auto* page = new QWidget(scroll);
        auto* pageLayout = new QVBoxLayout(page);
        pageLayout->setSpacing(kSpacing);
        pageLayout->setContentsMargins(0, 0, 0, 0);
        for (const EmojiGroup& group : kEmojiGroups)
            addSection(page, tr(group.title), emojiOf(group));
        scroll->setWidget(page);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
        scroll->setFixedSize(page->sizeHint().width() + scroll->verticalScrollBar()->sizeHint().width()
                                 + scroll->style()->pixelMetric(QStyle::PM_ScrollView_ScrollBarSpacing),
                             kEmojiViewHeight);
        layout->addWidget(scroll);
    }

    auto* action = new QWidgetAction(this);
    action->setDefaultWidget(content);
    addAction(action);
}

void SmileyPicker::insertInto(QLineEdit* input, const QString& code)
{
    const QString text = input->text();
    const bool selected = input->hasSelectedText();
    const QString before = text.first(selected ? input->selectionStart() : input->cursorPosition());
    const QString after = text.sliced(selected ? input->selectionEnd() : input->cursorPosition());
    const bool classic = classicCodes().contains(code);

    QString insert = code;
    if (!before.isEmpty() && !before.back().isSpace() && (classic || Smileys::endsWithCode(before)))
        insert.prepend(u' ');
    if (!after.isEmpty() && !after.front().isSpace() && (classic || Smileys::startsWithCode(after)))
        insert.append(u' ');
    input->insert(insert);   // keeps undo
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void SmileyPicker::addSection(QWidget* host, const QString& title, const QStringList& codes)
{
    auto* layout = static_cast<QVBoxLayout*>(host->layout());
    layout->addWidget(new QLabel(title, host));

    auto* grid = new QGridLayout;
    grid->setSpacing(kSpacing);
    grid->setColumnStretch(kColumns, 1);   // a short row stays left
    for (int i = 0; i < static_cast<int>(codes.size()); ++i) {
        const QString& code = codes[i];
        const QIcon icon = classicIcon(code);
        auto* btn = icon.isNull() ? new EmojiButton(code, host) : new QToolButton(host);
        if (!icon.isNull()) {
            btn->setIcon(icon);
            btn->setIconSize(QSize(24, 24));
            btn->setToolTip(code);
        }
        btn->setAccessibleName(code);
        btn->setFixedSize(kButtonSize, kButtonSize);
        btn->setAutoRaise(true);
        connect(btn, &QToolButton::clicked, this, [this, code] { pick(code); });
        grid->addWidget(btn, i / kColumns, i % kColumns);
    }
    layout->addLayout(grid);
}

void SmileyPicker::pick(const QString& code)
{
    insertInto(m_input, code);
    theUiState.addRecentSmiley(code);
    m_input->setFocus();
    close();
}

} // namespace eMule
