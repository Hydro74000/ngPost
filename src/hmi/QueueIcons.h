// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The icons of the window, drawn with QPainter so they follow the palette and
// need neither an emoji font nor image resources.
//
//========================================================================

#ifndef HMI_QUEUEICONS_H
#define HMI_QUEUEICONS_H

#include <QColor>
#include <QIcon>

namespace queueicons
{

enum class Glyph {
    Play,
    Pause,
    Stop,
    Next,
    Gear,
    Box,
    Clock,
    Warn,
    Lock,
    Up,
    Down,
    Top,
    Bottom,
    Trash,
    Edit,
    Search,
    Expand,
    PopOut,
    Chevron,
    Plus,
    List,
    Resume,
    Folder,
    Back,
    ChevronUp,
    Check,
    Dice,
    Upload,
    Eye,
    Shield,
    Log,
    Zoom,
    Copy,
    Cross,
    File,
    Dots,
    Hold,
    Right
};

QIcon icon(Glyph glyph, const QColor &color, int size = 16);

//! \a glyph in the ink of the buttons, read from the application each time it
//! is drawn: it is still readable once the theme changed.
QIcon inkIcon(Glyph glyph);
//! The same, in the colour of the links.
QIcon linkIcon(Glyph glyph);
//! The same, in the ink of the secondary texts.
QIcon muteIcon(Glyph glyph);
//! The same, in the colour of what cannot be undone.
QIcon badIcon(Glyph glyph);
//! The same in the ink of the texts, in the colour of the links once checked.
QIcon navIcon(Glyph glyph);

} // namespace queueicons

#endif // HMI_QUEUEICONS_H
