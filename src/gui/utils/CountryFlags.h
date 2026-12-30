#pragma once

/// @file CountryFlags.h
/// @brief Country flag icons and names for the "cc" field the daemon puts on client,
///        server, Kad contact and friend rows (MorphXT/EastShare IP2Country).
///
/// The flag sits right after the row's own icon in the name column, as in MorphXT.
/// The Country column shows the long name; it starts hidden and is toggled from
/// the list's header menu like any other column.
///
/// Settings are held here (seeded from UiState at startup) so the list models stay
/// free of UiState and compile standalone in the GUI tests.

#include <QAbstractItemView>
#include <QHeaderView>
#include <QIcon>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QStyledItemDelegate>
#include <QVariant>

namespace eMule {

/// Emits changed() when the flag settings change. Singleton.
class CountryFlagsNotifier : public QObject {
    Q_OBJECT

public:
    static CountryFlagsNotifier* instance();

signals:
    void changed();

private:
    using QObject::QObject;
};

/// Lets a composed "icon + flag" decoration keep its width instead of being
/// squeezed into the view's square icon size.
class FlagDecorationDelegate : public QStyledItemDelegate {
    Q_OBJECT

public:
    using QStyledItemDelegate::QStyledItemDelegate;

protected:
    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override;
};

namespace CountryFlags {

[[nodiscard]] bool showFlags();

/// Update the setting and repaint every bound view.
void setSettings(bool showFlags);

/// Repaint every bound view (e.g. after a new database arrived).
void notifyChanged();

/// Flag for an ISO 3166-1 alpha-2 code (any case); null when unknown or empty.
[[nodiscard]] QIcon flag(const QString& cc);

/// English long name ("Germany"), or the code itself when Qt doesn't know it.
[[nodiscard]] QString countryName(const QString& cc);

/// Country column text: the long name.
[[nodiscard]] QString columnText(const QString& cc);

/// Sort key for a Country column: the displayed text.
[[nodiscard]] inline QString sortKey(const QString& cc) { return columnText(cc); }

/// "Germany (DE)", empty when there is no country.
[[nodiscard]] QString tooltip(const QString& cc);

/// Rich-text flag image + "Germany (DE)" for a tool tip, escaped; empty without a country.
/// The flag shows whatever the flag setting says.
[[nodiscard]] QString tooltipHtml(const QString& cc);

/// Rich-text flag image + space to put before an own IP; empty when flags are off or unknown.
[[nodiscard]] QString flagHtml(const QString& cc);

/// @p html without flagHtml() images: a copied page can't load them.
[[nodiscard]] QString withoutFlagHtml(QString html);

/// @p base with the flag appended (16 + 2 + 18 px). Returns @p base when flags are
/// off. The flag slot is kept even without a country so names stay aligned.
/// A null @p base yields just the flag slot.
[[nodiscard]] QIcon withFlag(const QIcon& base, const QString& cc);

/// Country whose flag stands for a language tag: its region ("pt-BR" -> br), else the
/// language's home ("fr" -> fr, "en" -> gb); empty where no one country fits (ar, es-419).
[[nodiscard]] QString languageCountry(const QString& tag);

/// Languages of a file as a list cell: a flag each, those without one as "AR"; all as text
/// while flags are off. @p own: read from our copy, not stated by others.
[[nodiscard]] QVariant languagesCell(const QStringList& tags, bool own, int role);

/// Widen @p column's decoration for the flag and repaint on setting changes.
void bindFlagColumn(QAbstractItemView* view, int column = 0);

} // namespace CountryFlags

} // namespace eMule
