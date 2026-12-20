// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The display mode of ngPost's window (see UiTheme.h).
//
//========================================================================

#include "hmi/UiTheme.h"

#include <QApplication>
#include <QWidget>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QStyle>
#include <QStyleFactory>
#include <QStyleHints>
#include <QtMath>

namespace uitheme
{
namespace
{

//! What every palette of ngPost sets: none of its roles left to the system.
QPalette paletteOf(const QColor &window,
                   const QColor &base,
                   const QColor &text,
                   const QColor &disabled,
                   const QColor &highlight,
                   const QColor &link)
{
    QPalette p;
    p.setColor(QPalette::Window, window);
    p.setColor(QPalette::WindowText, text);
    p.setColor(QPalette::Base, base);
    p.setColor(QPalette::AlternateBase, window);
    p.setColor(QPalette::ToolTipBase, base);
    p.setColor(QPalette::ToolTipText, text);
    p.setColor(QPalette::PlaceholderText, disabled);
    p.setColor(QPalette::Text, text);
    p.setColor(QPalette::Button, window);
    p.setColor(QPalette::ButtonText, text);
    p.setColor(QPalette::BrightText, QColor(255, 80, 80));
    p.setColor(QPalette::Light, window.lighter(150));
    p.setColor(QPalette::Midlight, window.lighter(120));
    p.setColor(QPalette::Mid, window.darker(130));
    p.setColor(QPalette::Dark, window.darker(160));
    p.setColor(QPalette::Shadow, QColor(0, 0, 0));
    p.setColor(QPalette::Highlight, highlight);
    p.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
    p.setColor(QPalette::Link, link);
    p.setColor(QPalette::LinkVisited, link.darker(120));
    for (const QPalette::ColorRole role :
         { QPalette::WindowText, QPalette::Text, QPalette::ButtonText })
        p.setColor(QPalette::Disabled, role, disabled);
    p.setColor(QPalette::Disabled, QPalette::Highlight, disabled);
    return p;
}

QPalette lightPalette()
{
    return paletteOf(QColor(239, 239, 239),
                     QColor(255, 255, 255),
                     QColor(20, 20, 20),
                     QColor(150, 150, 150),
                     QColor(48, 140, 198),
                     QColor(0, 90, 180));
}

QPalette darkPalette()
{
    return paletteOf(QColor(45, 45, 48),
                     QColor(30, 30, 32),
                     QColor(230, 230, 230),
                     QColor(125, 125, 125),
                     QColor(42, 130, 218),
                     QColor(110, 170, 245));
}

//! The style the system gave, before any mode was forced.
QString &systemStyle()
{
    static QString name;
    return name;
}

bool &forced()
{
    static bool isForced = false;
    return isForced;
}

QPixmap glyph(Mode mode, const QColor &ink, qreal ratio)
{
    // Drawn on a 16 by 16 grid, at the screen's pixel ratio.
    QPixmap pixmap(QSize(16, 16) * ratio);
    pixmap.setDevicePixelRatio(ratio);
    pixmap.fill(Qt::transparent);
    QPainter p(&pixmap);
    p.setRenderHint(QPainter::Antialiasing);
    const QPointF centre(8, 8);
    QPen pen(ink, 1.5);
    pen.setCapStyle(Qt::RoundCap);
    switch (mode) {
    case Mode::Light: // a sun: a disc and eight rays
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawEllipse(centre, 3.0, 3.0);
        p.setPen(pen);
        for (int i = 0; i < 8; ++i) {
            const QPointF ray(qCos(i * M_PI / 4), qSin(i * M_PI / 4));
            p.drawLine(centre + ray * 5.2, centre + ray * 7.0);
        }
        break;
    case Mode::Dark: { // a crescent moon
        QPainterPath moon;
        moon.addEllipse(centre, 6.0, 6.0);
        QPainterPath bite;
        bite.addEllipse(QPointF(11.5, 4.5), 5.0, 5.0);
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawPath(moon.subtracted(bite));
        break;
    }
    case Mode::Auto: { // half light, half dark: the system's
        p.setPen(pen);
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(centre, 6.0, 6.0);
        QPainterPath half;
        half.moveTo(centre.x(), centre.y() - 6.0);
        half.arcTo(QRectF(2, 2, 12, 12), 90, 180);
        half.closeSubpath();
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawPath(half);
        break;
    }
    }
    return pixmap;
}

} // namespace

QString name(Mode mode)
{
    switch (mode) {
    case Mode::Light: return QStringLiteral("light");
    case Mode::Dark: return QStringLiteral("dark");
    case Mode::Auto: break;
    }
    return QStringLiteral("auto");
}

Mode next(Mode mode)
{
    switch (mode) {
    case Mode::Light: return Mode::Dark;
    case Mode::Dark: return Mode::Auto;
    case Mode::Auto: break;
    }
    return Mode::Light;
}

bool parse(const QString &text, Mode &mode)
{
    for (const Mode candidate : { Mode::Auto, Mode::Light, Mode::Dark })
        if (text.trimmed().compare(name(candidate), Qt::CaseInsensitive) == 0) {
            mode = candidate;
            return true;
        }
    return false;
}

void apply(Mode mode)
{
    if (systemStyle().isEmpty())
        systemStyle() = QApplication::style()->name();
    if (mode == Mode::Auto && !forced())
        return; // the system's style and palette are there already
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // Asked of the platform too: Windows draws the title bar with it.
    QGuiApplication::styleHints()->setColorScheme(mode == Mode::Light ? Qt::ColorScheme::Light
                                                      : mode == Mode::Dark
                                                      ? Qt::ColorScheme::Dark
                                                      : Qt::ColorScheme::Unknown);
#endif
    if (mode == Mode::Auto) {
        if (QStyleFactory::keys().contains(systemStyle(), Qt::CaseInsensitive))
            QApplication::setStyle(systemStyle());
        // No role set: every one is the platform's again, and follows it.
        QApplication::setPalette(QPalette());
        forced() = false;
        repolishStyleSheets();
        return;
    }
    if (QApplication::style()->name().compare(QLatin1String("fusion"), Qt::CaseInsensitive) != 0)
        QApplication::setStyle(QStringLiteral("Fusion"));
    QApplication::setPalette(mode == Mode::Dark ? darkPalette() : lightPalette());
    forced() = true;
    repolishStyleSheets();
}

void repolishStyleSheets()
{
    // Its own style sheet set again repolishes a widget and all it holds;
    // their palette(...) references read the palette anew (a user saw the
    // fields of the previous mode).
    for (QWidget *top : QApplication::topLevelWidgets()) {
        QList<QWidget *> widgets = top->findChildren<QWidget *>();
        widgets.prepend(top);
        for (QWidget *widget : std::as_const(widgets))
            if (const QString sheet = widget->styleSheet(); !sheet.isEmpty())
                widget->setStyleSheet(sheet);
    }
}

QIcon icon(Mode mode, const QColor &ink)
{
    QIcon icon;
    icon.addPixmap(glyph(mode, ink, 1.0));
    icon.addPixmap(glyph(mode, ink, 2.0));
    return icon;
}

} // namespace uitheme
