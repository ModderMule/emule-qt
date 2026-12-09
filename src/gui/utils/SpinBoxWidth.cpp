#include "pch.h"
#include "utils/SpinBoxWidth.h"
#include <QAbstractItemView>
#include <QDateTimeEdit>
#include <QDialog>
#include <QEvent>
#include <QHash>
#include <QSpinBox>
#include <algorithm>

namespace eMule::SpinBoxWidth {

namespace {

constexpr int kPad = 10;   // cursor and the style's inner margins

struct Measure {
    int common = 0;   // seven-digit field
    int chrome = 0;   // frame + buttons around the text
};

/// Per font: building a probe per field would be one widget per spin box.
Measure measure(const QFont& font)
{
    static QHash<QString, Measure> cache;
    const QString key = font.key();
    if (auto it = cache.constFind(key); it != cache.constEnd())
        return *it;
    QSpinBox probe;
    probe.setFont(font);
    probe.setRange(0, 9'999'999);
    const int text = probe.fontMetrics().horizontalAdvance(QStringLiteral("9999999"));
    const Measure m{probe.sizeHint().width() + kPad, std::max(0, probe.sizeHint().width() - text)};
    cache.insert(key, m);
    return m;
}

/// Delegate editors get their geometry from the view; a minimum would override it.
bool inItemView(const QWidget* w)
{
    for (const QWidget* p = w->parentWidget(); p && !p->isWindow(); p = p->parentWidget())
        if (qobject_cast<const QAbstractItemView*>(p))
            return true;
    return false;
}

} // namespace

void fit(QAbstractSpinBox* spin)
{
    if (!spin || qobject_cast<QDateTimeEdit*>(spin) || inItemView(spin))
        return;
    const Measure m = measure(spin->font());
    int width = std::max(m.common, spin->sizeHint().width() + kPad);
    if (!spin->specialValueText().isEmpty())
        width = std::max(width, spin->fontMetrics().horizontalAdvance(spin->specialValueText())
                                    + m.chrome + kPad);
    spin->setMinimumWidth(width);
    if (spin->maximumWidth() < width)
        spin->setMaximumWidth(width);
}

void fitAll(QWidget* root)
{
    if (!root)
        return;
    for (auto* spin : root->findChildren<QAbstractSpinBox*>())
        fit(spin);
}

bool DialogFilter::eventFilter(QObject* watched, QEvent* event)
{
    switch (event->type()) {
    case QEvent::Polish:
        if (auto* spin = qobject_cast<QAbstractSpinBox*>(watched))
            if (qobject_cast<QDialog*>(spin->window()))
                fit(spin);
        break;
    case QEvent::Show:
        if (auto* dialog = qobject_cast<QDialog*>(watched))
            fitAll(dialog);
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

} // namespace eMule::SpinBoxWidth
