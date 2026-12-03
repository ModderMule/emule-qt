/// @file CandidateName.cpp
/// @brief Like names of one file on two networks — implementation.

#include "CandidateName.h"

#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>

namespace eMule {

QStringList candidateWords(const QString& name)
{
    static const QRegularExpression separators(QStringLiteral("[^\\p{L}\\p{N}]+"));
    const qsizetype dot = name.lastIndexOf(u'.');
    const QString base = (dot > 0 ? name.left(dot) : name).normalized(QString::NormalizationForm_KC).toCaseFolded();
    QStringList words;
    for (const QString& w : base.split(separators, Qt::SkipEmptyParts))
        if (!words.contains(w))
            words << w;
    return words;
}

bool candidateNameMatches(const QString& a, const QString& b)
{
    if (QFileInfo(a).suffix().compare(QFileInfo(b).suffix(), Qt::CaseInsensitive) != 0)
        return false;
    const QStringList wa = candidateWords(a);
    const QStringList wb = candidateWords(b);
    const QStringList& shorter = wa.size() <= wb.size() ? wa : wb;
    const QStringList& longer = wa.size() <= wb.size() ? wb : wa;
    if (shorter.isEmpty())
        return false;
    const auto same = std::ranges::count_if(shorter, [&](const QString& w) { return longer.contains(w); });
    return same * 10 >= shorter.size() * 6;
}

} // namespace eMule
