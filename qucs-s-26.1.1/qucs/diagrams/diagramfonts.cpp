/*
 * diagramfonts.cpp - the fonts of a diagram's texts
 *
 * This file is part of Qucs-S.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include "diagramfonts.h"

#include "settings.h"

#include <QCoreApplication>
#include <QStringList>
#include <QUrl>

#include <cmath>

namespace qucs_s::diagramfonts {

namespace {

const char* const kKeys[kRoles] = {"",          "title",     "x_label",       "y_label",
                                   "y2_label",  "x_numbers", "y_numbers",     "y2_numbers",
                                   "legend",    "markers",   "text"};

const char* const kDefaultKey = "DiagramFonts";

QString tr(const char* text) { return QCoreApplication::translate("DiagramFonts", text); }

} // namespace

QList<Role> allRoles()
{
    QList<Role> all;
    for (int r = 1; r < kRoles; ++r) all << Role(r);
    return all;
}

QString keyOf(Role role)
{
    return QString::fromLatin1(kKeys[size_t(role)]);
}

std::optional<Role> roleNamed(const QString& key)
{
    for (int r = 1; r < kRoles; ++r)
        if (key == QLatin1String(kKeys[r])) return Role(r);
    return std::nullopt;
}

QString fontText(const QFont& font)
{
    if (font.family().isEmpty()) return QString();
    const double points = font.pointSizeF() > 0 ? font.pointSizeF() : QFont().pointSizeF();
    QString flags;
    if (font.italic()) flags += QLatin1Char('i');
    if (font.underline()) flags += QLatin1Char('u');
    if (font.strikeOut()) flags += QLatin1Char('s');
    QString text = QString::fromLatin1(QUrl::toPercentEncoding(font.family())) + QLatin1Char(',')
                   + QString::number(points, 'g', 4) + QLatin1Char(',') + QString::number(int(font.weight()));
    if (!flags.isEmpty()) text += QLatin1Char(',') + flags;
    return text;
}

std::optional<QFont> fontFromText(const QString& text)
{
    const QStringList fields = text.split(QLatin1Char(','));
    if (fields.size() < 3 || fields.size() > 4) return std::nullopt;
    const QString family = QUrl::fromPercentEncoding(fields.at(0).toLatin1());
    bool sized = false, weighed = false;
    const double points = fields.at(1).toDouble(&sized);
    const int weight = fields.at(2).toInt(&weighed);
    if (family.isEmpty() || !sized || !weighed || !std::isfinite(points) || points < 1 || points > 500 || weight < 1
        || weight > 1000)
        return std::nullopt;
    const QString flags = fields.value(3);
    for (const QChar c : flags)
        if (c != QLatin1Char('i') && c != QLatin1Char('u') && c != QLatin1Char('s')) return std::nullopt;
    QFont font(family);
    font.setPointSizeF(points);
    font.setWeight(QFont::Weight(weight));
    font.setItalic(flags.contains(QLatin1Char('i')));
    font.setUnderline(flags.contains(QLatin1Char('u')));
    font.setStrikeOut(flags.contains(QLatin1Char('s')));
    return font;
}

QString fontLabel(const QFont& font)
{
    const QString size = font.pointSizeF() > 0 ? tr("%1 pt").arg(font.pointSizeF(), 0, 'g', 4) : tr("%1 px").arg(font.pixelSize());
    QStringList style;
    const int weight = font.weight();
    if (weight >= QFont::Black) style << tr("Black");
    else if (weight >= QFont::ExtraBold) style << tr("Extra Bold");
    else if (weight >= QFont::Bold) style << tr("Bold");
    else if (weight >= QFont::DemiBold) style << tr("Semi Bold");
    else if (weight <= QFont::ExtraLight) style << tr("Thin");
    else if (weight <= QFont::Light) style << tr("Light");
    if (font.italic()) style << tr("Italic");
    if (font.underline()) style << tr("Underline");
    if (font.strikeOut()) style << tr("Strike-out");
    QString text = font.family() + QLatin1Char(' ') + size;
    if (!style.isEmpty()) text += QStringLiteral(", ") + style.join(QLatin1Char(' '));
    return text;
}

QFont automaticFont(Role role, const QFont& base)
{
    if (role != Role::Title) return base;
    QFont font = base;
    font.setBold(true);
    if (font.pointSizeF() > 0) font.setPointSizeF(font.pointSizeF() * 1.2);
    else if (font.pixelSize() > 0) font.setPixelSize(font.pixelSize() * 6 / 5);
    return font;
}

std::optional<QFont> Fonts::chosen(Role role) const
{
    return m_fonts[size_t(role)];
}

void Fonts::choose(Role role, const std::optional<QFont>& font)
{
    if (role == Role::None) return;
    // (Only what a diagram's line keeps: its family, size, weight, slant
    // and lines - so that a font chosen reads back equal to itself.)
    m_fonts[size_t(role)] = font ? fontFromText(fontText(*font)) : std::nullopt;
}

bool Fonts::isAutomatic() const
{
    for (const auto& f : m_fonts)
        if (f) return false;
    return true;
}

QFont Fonts::of(Role role, const QFont& base) const
{
    if (const auto& f = m_fonts[size_t(role)]) return *f;
    return automaticFont(role, base);
}

QString Fonts::toString() const
{
    QStringList items;
    for (int r = 1; r < kRoles; ++r)
        if (const auto& f = m_fonts[size_t(r)]) items << QLatin1String(kKeys[r]) + QLatin1Char('=') + fontText(*f);
    return items.join(QLatin1Char(' '));
}

Fonts Fonts::fromString(const QString& text)
{
    Fonts fonts;
    for (const QString& item : text.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
        const auto role = roleNamed(item.section(QLatin1Char('='), 0, 0));
        if (!role) continue;
        if (const auto font = fontFromText(item.section(QLatin1Char('='), 1))) fonts.m_fonts[size_t(*role)] = font;
    }
    return fonts;
}

bool Fonts::operator==(const Fonts& other) const
{
    for (int r = 0; r < kRoles; ++r) {
        const auto& a = m_fonts[size_t(r)];
        const auto& b = other.m_fonts[size_t(r)];
        if (bool(a) != bool(b) || (a && fontText(*a) != fontText(*b))) return false;
    }
    return true;
}

Fonts defaultForNewDiagrams()
{
    return Fonts::fromString(_settings::Get().item<QString>(QLatin1String(kDefaultKey)));
}

void setDefaultForNewDiagrams(const Fonts& fonts)
{
    _settings::Get().setItem<QString>(QLatin1String(kDefaultKey), fonts.toString());
}

} // namespace qucs_s::diagramfonts
