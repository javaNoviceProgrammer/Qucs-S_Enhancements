/*
 * diagramfonts.h - the fonts of a diagram's texts: its title, each axis'
 *                  label and numbers, the legend, the markers, a table's
 *                  texts (the diagram dialog's Fonts tab)
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef QUCS_DIAGRAMFONTS_H
#define QUCS_DIAGRAMFONTS_H

#include <QFont>
#include <QList>
#include <QString>

#include <array>
#include <optional>

/*!
 * \brief The fonts a diagram's texts are drawn in, text by text.
 *
 * Each is automatic or a font chosen for it. Automatic is how Qucs-S has
 * drawn diagrams: the document font (Settings), the title in it bold and
 * a fifth larger. A chosen font is the whole of it - its family, size,
 * weight, slant, underline and strike-out - whatever the document font
 * is. The colours are the Theme tab's.
 */
namespace qucs_s::diagramfonts {

/// The texts of a diagram, each in a font of its own.
enum class Role : unsigned char {
    None = 0,      ///< not one: drawn in the font of what it is in
    Title,
    XLabel,        ///< the x axis' label (or the names of its variables)
    YLabel,        ///< the left y axis'
    RightLabel,    ///< the right y axis' (a 3D diagram's z axis)
    XNumbers,      ///< the numbers on the x axis' ticks
    YNumbers,
    RightNumbers,
    Legend,
    Markers,
    Text,          ///< a table's texts
};
constexpr int kRoles = int(Role::Text) + 1;

/// All texts, in the order the Fonts tab lists them.
QList<Role> allRoles();
/// The name a text has in a saved diagram and in Claude's tools
/// ("title", "x_label", "y_numbers", "legend", ...).
QString keyOf(Role role);
std::optional<Role> roleNamed(const QString& key);

/// A font as a diagram's line keeps it: its family (percent-encoded, so
/// that it holds no space, comma or quote), its size in points, its
/// weight, and i, u and s for italic, underline and strike-out:
/// "Helvetica%20Neue,14,700,i". Empty for an invalid font.
QString fontText(const QFont& font);
/// Read back; nullopt when it does not read.
std::optional<QFont> fontFromText(const QString& text);
/// A font as the Fonts tab writes it: "Helvetica Neue 14 pt, Bold Italic".
QString fontLabel(const QFont& font);

/// The fonts chosen for a diagram's texts; the others are automatic.
class Fonts
{
public:
    /// The font chosen for \a role; nullopt when it is automatic.
    std::optional<QFont> chosen(Role role) const;
    /// Chooses \a font for \a role; nullopt makes it automatic.
    void choose(Role role, const std::optional<QFont>& font);
    bool isAutomatic() const;
    /// \a role's font: the one chosen, else the automatic one from
    /// \a base (the document font; the title's bold and a fifth larger).
    QFont of(Role role, const QFont& base) const;
    /// The fonts chosen, as a diagram's line keeps them:
    /// "title=Helvetica,16,700 x_numbers=Arial,9,400"; empty when all are
    /// automatic.
    QString toString() const;
    /// Read back; a name not known or a font that does not read is left
    /// out (automatic).
    static Fonts fromString(const QString& text);

    bool operator==(const Fonts& other) const;
    bool operator!=(const Fonts& other) const { return !(*this == other); }

private:
    std::array<std::optional<QFont>, kRoles> m_fonts;
};

/// The automatic font of \a role on \a base: \a base, the title's bold and
/// a fifth larger.
QFont automaticFont(Role role, const QFont& base);

/// The fonts a diagram placed from now on starts with (the Fonts tab's
/// "Save as Default for New Diagrams"); all automatic unless one was saved.
Fonts defaultForNewDiagrams();
void setDefaultForNewDiagrams(const Fonts& fonts);

} // namespace qucs_s::diagramfonts

#endif
