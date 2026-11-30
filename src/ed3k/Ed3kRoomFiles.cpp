/// @file Ed3kRoomFiles.cpp
/// @brief Room list files — implementation.

#include "Ed3kRoomFiles.h"

#include "Ed3kSession.h"

#include <QRegularExpression>
#include <QSet>

namespace eMule::ed3k {

Ed3kRoomFiles::Ed3kRoomFiles(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kBlobFiles(session, configDir, QStringLiteral("room files"), QStringLiteral("room-file"), parent)
{
    if (m_session.isRunning())
        start();
}

QString Ed3kRoomFiles::fileNameOf(const QString& title)
{
    // §5.1: no path, nothing is cut off
    QString clean = title;
    for (QChar& c : clean)
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c.category() == QChar::Other_Control)
            c = QLatin1Char('_');
    QString name = safeName(clean.simplified(), QStringLiteral("room"));
    // alphabets only: scripts without spaces are split into pairs already (Protocol.md §10.1)
    static const QRegularExpression wordRx(QStringLiteral("[\\p{Latin}\\p{Cyrillic}\\p{Greek}]+"));
    QStringList words;
    for (auto it = wordRx.globalMatch(title.toCaseFolded()); it.hasNext();)
        words << it.next().captured();
    QSet<QString> have(words.cbegin(), words.cend());
    int added = 0;
    for (const QString& w : std::as_const(words))
        for (int n = kPrefixMin; n < w.size(); ++n) {
            const QString prefix = w.left(n);
            if (added == kPrefixesMax || name.toUtf8().size() + 1 + prefix.toUtf8().size() > kNameMax)
                return name + kSuffix;
            if (have.contains(prefix))
                continue;
            have.insert(prefix);
            name += QLatin1Char(' ') + prefix;
            ++added;
        }
    return name + kSuffix;
}

bool Ed3kRoomFiles::isKind(QByteArrayView file) const
{
    // §5.1: "ed3kroom" ‖ 0x01
    return file.startsWith(QByteArrayView("ed3kroom\x01", 9));
}

} // namespace eMule::ed3k
