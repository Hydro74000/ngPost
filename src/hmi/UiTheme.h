// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The display mode the user picks for ngPost's window (UI_THEME): light,
// dark, or the system's own. Light and dark use the Fusion style with a
// palette of their own, the same on every platform (a platform may ignore a
// requested colour scheme); auto gives the system's style and palette back.
// Everything palette-aware in ngPost then follows, as for a system switch.
//
//========================================================================

#ifndef HMI_UITHEME_H
#define HMI_UITHEME_H

#include <QColor>
#include <QIcon>
#include <QString>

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
//! Applies @p mode to the whole application. Auto changes nothing until a
//! mode was forced: the system's style and palette are there already.
void apply(Mode mode);
//! Widgets under a style sheet keep the palette they were polished with,
//! their style sheet's palette(...) colours too: polished again, with the
//! application's palette as it is now.
void repolishStyleSheets();
//! The icon of @p mode, drawn in @p ink: a sun, a moon, a half-filled circle.
QIcon icon(Mode mode, const QColor &ink);

} // namespace uitheme

#endif // HMI_UITHEME_H
