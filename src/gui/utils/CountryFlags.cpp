#include "pch.h"
/// @file CountryFlags.cpp
/// @brief Country flag icons, names and the Country column binding.

#include "utils/CountryFlags.h"
#include "media/MediaInfo.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QHeaderView>
#include <QLocale>
#include <QPainter>
#include <QPixmap>
#include <QRegularExpression>

namespace eMule {

namespace {

constexpr int kIconSize = 16;
constexpr int kGap = 2;
constexpr int kFlagWidth = 18;   // flag 18x12 (incl. frame) plus 2 px top/bottom

bool s_showFlags = true;

[[nodiscard]] qreal pixelRatio()
{
    return qApp ? qApp->devicePixelRatio() : 1.0;
}

/// The countries' flags side by side (cached); null without one.
[[nodiscard]] QIcon flagsIcon(const QStringList& countries)
{
    if (countries.isEmpty())
        return {};
    static QHash<QString, QIcon> cache;
    const QString key = countries.join(u'/');
    if (const auto it = cache.constFind(key); it != cache.cend())
        return *it;

    constexpr int kStep = kFlagWidth + kGap;
    const qreal dpr = pixelRatio();
    QPixmap pm(qRound((countries.size() * kStep - kGap) * dpr), qRound(kIconSize * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    {
        QPainter p(&pm);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        int x = 0;
        for (const QString& cc : countries) {
            p.drawPixmap(QRect(x, 0, kFlagWidth, kIconSize),
                         CountryFlags::flag(cc).pixmap(QSize(kFlagWidth, kIconSize), dpr));
            x += kStep;
        }
    }
    const QIcon icon(pm);
    cache.insert(key, icon);
    return icon;
}

} // namespace

namespace CountryFlags {

bool showFlags()
{
    return s_showFlags;
}

void setSettings(bool showFlags)
{
    if (showFlags == s_showFlags)
        return;
    s_showFlags = showFlags;
    notifyChanged();
}

QIcon flag(const QString& cc)
{
    static QHash<QString, QIcon> cache;
    if (cc.size() != 2)
        return {};
    const QString key = cc.toLower();
    if (const auto it = cache.constFind(key); it != cache.cend())
        return *it;

    // 18x16 base plus @2x/@3x for HiDPI (old MorphXT-only codes have 1x only)
    QIcon icon;
    const QString base = QStringLiteral(":/flags/") + key;
    if (const QString path = base + QStringLiteral(".png"); QFile::exists(path)) {
        icon.addFile(path, QSize(kFlagWidth, kIconSize));
        for (const int scale : {2, 3}) {
            const QString hd = base + QStringLiteral("@%1x.png").arg(scale);
            if (QFile::exists(hd))
                icon.addFile(hd, QSize(kFlagWidth * scale, kIconSize * scale));
        }
    }
    cache.insert(key, icon);
    return icon;
}

QString countryName(const QString& cc)
{
    if (cc.isEmpty())
        return {};
    const QLocale::Territory t = QLocale::codeToTerritory(cc.toUpper());
    if (t == QLocale::AnyTerritory)
        return cc.toUpper();
    return QLocale::territoryToString(t);
}

QString columnText(const QString& cc)
{
    return countryName(cc);
}

QString tooltip(const QString& cc)
{
    if (cc.isEmpty())
        return {};
    return QStringLiteral("%1 (%2)").arg(countryName(cc), cc.toUpper());
}

QString tooltipHtml(const QString& cc)
{
    const QString text = tooltip(cc);
    if (text.isEmpty())
        return {};
    // rich text picks the @2x/@3x file on HiDPI by itself
    const QString path = QStringLiteral(":/flags/%1.png").arg(cc.toLower());
    if (!QFile::exists(path))
        return text.toHtmlEscaped();
    return QStringLiteral("<img src=\"%1\" width=\"%2\" height=\"%3\" align=\"middle\">&nbsp;%4")
        .arg(argStr(path), argStr(kFlagWidth), argStr(kIconSize), argStr(text.toHtmlEscaped()));
}

QString flagHtml(const QString& cc)
{
    if (!showFlags() || flag(cc).isNull())
        return {};
    return QStringLiteral("<img src=\":/flags/%1.png\" width=\"%2\" height=\"%3\" align=\"middle\">&nbsp;")
        .arg(cc.toLower(), QString::number(kFlagWidth), QString::number(kIconSize));
}

QString withoutFlagHtml(QString html)
{
    static const QRegularExpression re(QStringLiteral("<img src=\":/flags/[^>]*>&nbsp;"));
    return html.remove(re);
}

QIcon withFlag(const QIcon& base, const QString& cc)
{
    if (!showFlags())
        return base;

    static QHash<QString, QIcon> cache;
    const QString key = QStringLiteral("%1/%2").arg(base.isNull() ? 0 : base.cacheKey())
                            .arg(cc.toLower());
    if (const auto it = cache.constFind(key); it != cache.cend())
        return *it;

    const qreal dpr = pixelRatio();
    // A base that is already two icons wide (source rows) keeps its width.
    int baseWidth = kIconSize;
    if (const QList<QSize> sizes = base.availableSizes();
        !sizes.isEmpty() && sizes.constFirst().height() > 0
        && sizes.constFirst().width() > sizes.constFirst().height())
        baseWidth = kIconSize * sizes.constFirst().width() / sizes.constFirst().height();
    const int flagX = base.isNull() ? 0 : baseWidth + kGap;
    const int width = flagX + kFlagWidth;
    QPixmap pm(qRound(width * dpr), qRound(kIconSize * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    {
        QPainter p(&pm);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        if (!base.isNull())
            base.paint(&p, QRect(0, 0, baseWidth, kIconSize));
        if (const QIcon f = flag(cc); !f.isNull())
            p.drawPixmap(QRect(flagX, 0, kFlagWidth, kIconSize),
                         f.pixmap(QSize(kFlagWidth, kIconSize), dpr));
    }
    QIcon icon(pm);
    if (cache.size() > 2000)
        cache.clear();
    cache.insert(key, icon);
    return icon;
}

QString languageCountry(const QString& tag)
{
    const QStringList parts = tag.toLower().split(u'-');
    if (parts.size() > 1)
        return parts.at(1).size() == 2 ? parts.at(1) : QString();
    // only languages with one obvious country
    static const QHash<QString, QString> home = [] {
        QHash<QString, QString> h;
        const QStringList pairs = QStringLiteral(
            "af:za am:et az:az be:by bg:bg bn:bd bs:ba cs:cz da:dk de:de dv:mv dz:bt el:gr en:gb es:es et:ee "
            "fa:ir fi:fi fil:ph fr:fr ga:ie he:il hi:in hr:hr hu:hu hy:am id:id is:is it:it ja:jp ka:ge kk:kz "
            "km:kh ko:kr ky:kg lb:lu lo:la lt:lt lv:lv mk:mk mn:mn ms:my mt:mt my:mm nb:no ne:np nl:nl nn:no "
            "no:no pl:pl ps:af pt:pt ro:ro ru:ru si:lk sk:sk sl:si so:so sq:al sr:rs sv:se tg:tj th:th tk:tm "
            "tr:tr uk:ua ur:pk uz:uz vi:vn yue:hk zh:cn").split(u' ');
        for (const QString& p : pairs)
            h.insert(p.section(u':', 0, 0), p.section(u':', 1));
        return h;
    }();
    return home.value(parts.constFirst());
}

QVariant languagesCell(const QStringList& tags, bool own, int role)
{
    const auto names = [&tags] {
        QStringList out;
        for (const QString& tag : tags)
            out.append(mediaLanguageName(tag));
        return out;
    };
    switch (role) {
    case Qt::DisplayRole:
    case Qt::DecorationRole: {
        QStringList countries, labels;
        for (const QString& tag : tags) {
            const QString cc = showFlags() ? languageCountry(tag) : QString();
            QStringList& list = flag(cc).isNull() ? labels : countries;
            const QString shown = flag(cc).isNull() ? tag.toUpper() : cc;
            if (!list.contains(shown))
                list.append(shown);
        }
        if (role == Qt::DisplayRole)
            return labels.join(QStringLiteral(" · "));
        return countries.isEmpty() ? QVariant() : QVariant(flagsIcon(countries));
    }
    case Qt::UserRole:
    case Qt::AccessibleTextRole:
        return names().join(QStringLiteral(", "));
    case Qt::ToolTipRole:
        if (tags.isEmpty())
            return QCoreApplication::translate("CountryFlags", "Audio languages unknown");
        return QString(names().join(u'\n') + QStringLiteral("\n\n")
                       + (own ? QCoreApplication::translate("CountryFlags", "Read from your copy of the file.")
                              : QCoreApplication::translate("CountryFlags", "As stated by the indexer or publisher, not checked.")));
    default:
        return {};
    }
}

void bindFlagColumn(QAbstractItemView* view, int column)
{
    view->setItemDelegateForColumn(column, new FlagDecorationDelegate(view));
    QObject::connect(CountryFlagsNotifier::instance(), &CountryFlagsNotifier::changed, view,
                     [view] {
                         // Width changes with the flag, so re-query size hints too
                         view->doItemsLayout();
                         view->viewport()->update();
                     });
}

void notifyChanged()
{
    emit CountryFlagsNotifier::instance()->changed();
}

} // namespace CountryFlags

CountryFlagsNotifier* CountryFlagsNotifier::instance()
{
    static auto* s_instance = new CountryFlagsNotifier(qApp);
    return s_instance;
}

void FlagDecorationDelegate::initStyleOption(QStyleOptionViewItem* option,
                                             const QModelIndex& index) const
{
    // The base call fits the icon into the view's square icon size; keep that height
    const int h = option->decorationSize.isValid() ? option->decorationSize.height() : kIconSize;
    QStyledItemDelegate::initStyleOption(option, index);
    if (!(option->features & QStyleOptionViewItem::HasDecoration))
        return;
    const QList<QSize> sizes = option->icon.availableSizes();
    if (sizes.isEmpty())
        return;
    const QSize s = sizes.constFirst();
    if (s.height() <= 0 || s.width() <= s.height())
        return;
    option->decorationSize = QSize(h * s.width() / s.height(), h);
}

} // namespace eMule
