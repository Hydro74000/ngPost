// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The look of ngPost: its colours, light and dark, the same on every platform
// (Fusion style, a palette of its own), and the style sheet of the pages that
// have the new design. The user picks light, dark, or auto (UI_THEME), which is
// whichever of the two the system uses, and follows it.
//
//========================================================================

#ifndef HMI_UITHEME_H
#define HMI_UITHEME_H

#include <QColor>
#include <QIcon>
#include <QString>

class QFont;
class QWidget;

namespace uitheme
{

enum class Mode {
    Auto,
    Light,
    Dark
};

//! "auto", "light" or "dark": what UI_THEME holds.
QString name(Mode mode);
//! @p text as UI_THEME reads it, any case; false, @p mode left as it was, if
//! it names no mode.
bool parse(const QString &text, Mode &mode);
//! The mode a click on the theme button goes to: light, dark, auto, light...
Mode next(Mode mode);
//! Applies @p mode to the whole application.
void apply(Mode mode);
//! Widgets under a style sheet keep the palette they were polished with,
//! their style sheet's palette(...) colours too: polished again, with the
//! application's palette as it is now.
void repolishStyleSheets();

//! The colours of a theme, named after what they are used for.
struct Colors
{
    QColor window, base, rail, line, control, text, mute;
    QColor accent, accentHover, link, soft;
    QColor ok, okSoft, warn, warnSoft, bad;
    QColor controlHover, off, offText, hover, press, baseHover, basePress, accentPress, softHover;
    QColor warnHover, badSoft, badPress, match;
};
const Colors &colors(bool dark);
//! Those shown now.
const Colors &colors();
bool isDark();

//! Gives @p page, and the dialogs it opens, the style sheet of the new design,
//! sized after @p font; repolishStyleSheets() keeps it up with the theme.
void dress(QWidget *page, const QFont &font);
//! How much larger than in the design a page in @p font is drawn.
qreal scaleOf(const QFont &font);
//! What @p widget is in that style sheet, by one of its names there ("h1",
//! "card", "primary", "flat", "link"...); "" for the plain one. Any time.
void setLook(QWidget *widget, const char *look);
//! Property of a button whose icon is not 16 px wide at 100 %: that width.
inline constexpr char kIconSizeProperty[] = "unscaledIconSize";
//! Digits, passwords, drawn names: in the fixed font of the system.
void setMono(QWidget *widget);
//! That font, its size left to who shows it.
QFont monoFont();

//! The icon of @p mode, drawn in @p ink: a sun, a moon, a half-filled circle.
QIcon icon(Mode mode, const QColor &ink);

} // namespace uitheme

#endif // HMI_UITHEME_H
