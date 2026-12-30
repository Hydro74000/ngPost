// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "QueueIcons.h"

#include <QApplication>
#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QPolygonF>

#include <initializer_list>

namespace queueicons
{

namespace
{
constexpr qreal kGrid = 24.0; //!< the side of the square every glyph is drawn on
constexpr qreal kStroke = 2.0;

//! Drawing context on the grid, scaled to the requested size.
struct Pen
{
    QPainter *p = nullptr;
    QColor color;

    void fill(std::initializer_list<QPointF> points) const
    {
        p->setBrush(color);
        p->drawPolygon(QPolygonF(points));
        p->setBrush(Qt::NoBrush);
    }
    void line(std::initializer_list<QPointF> points) const { p->drawPolyline(QPolygonF(points)); }
    void dot(qreal x, qreal y) const { p->drawPoint(QPointF(x, y)); }
    void circle(qreal x, qreal y, qreal radius) const
    {
        p->drawEllipse(QPointF(x, y), radius, radius);
    }
    void box(const QRectF &rect, qreal radius) const { p->drawRoundedRect(rect, radius, radius); }
};

bool drawMedia(Glyph glyph, const Pen &d)
{
    switch (glyph) {
    case Glyph::Play: d.fill({ { 7, 4 }, { 19, 12 }, { 7, 20 } }); return true;
    case Glyph::Next:
        d.fill({ { 5, 5 }, { 14, 12 }, { 5, 19 } });
        d.line({ { 18, 5 }, { 18, 19 } });
        return true;
    case Glyph::Pause:
        d.line({ { 8, 5 }, { 8, 19 } });
        d.line({ { 16, 5 }, { 16, 19 } });
        return true;
    case Glyph::Stop: d.box({ 6, 6, 12, 12 }, 1.5); return true;
    case Glyph::Hold:
        d.circle(12, 12, 9);
        d.line({ { 10, 9 }, { 10, 15 } });
        d.line({ { 14, 9 }, { 14, 15 } });
        return true;
    case Glyph::Resume:
        d.p->drawArc(QRectF(4, 4, 16, 16), 50 * 16, 290 * 16);
        d.line({ { 18, 3 }, { 18, 7.5 }, { 13.5, 7.5 } });
        return true;
    default: return false;
    }
}

bool drawMoves(Glyph glyph, const Pen &d)
{
    switch (glyph) {
    case Glyph::Up:
        d.line({ { 12, 20 }, { 12, 5 } });
        d.line({ { 6, 11 }, { 12, 5 }, { 18, 11 } });
        return true;
    case Glyph::Down:
        d.line({ { 12, 4 }, { 12, 19 } });
        d.line({ { 6, 13 }, { 12, 19 }, { 18, 13 } });
        return true;
    case Glyph::Top:
        d.line({ { 5, 4 }, { 19, 4 } });
        d.line({ { 12, 20 }, { 12, 9 } });
        d.line({ { 6, 15 }, { 12, 9 }, { 18, 15 } });
        return true;
    case Glyph::Bottom:
        d.line({ { 5, 20 }, { 19, 20 } });
        d.line({ { 12, 4 }, { 12, 15 } });
        d.line({ { 6, 9 }, { 12, 15 }, { 18, 9 } });
        return true;
    case Glyph::Chevron: d.line({ { 7, 10 }, { 12, 15 }, { 17, 10 } }); return true;
    case Glyph::ChevronUp: d.line({ { 7, 14 }, { 12, 9 }, { 17, 14 } }); return true;
    case Glyph::Right: d.line({ { 9, 5 }, { 16, 12 }, { 9, 19 } }); return true;
    case Glyph::Back: d.line({ { 15, 5 }, { 8, 12 }, { 15, 19 } }); return true;
    default: return false;
    }
}

void drawGear(const Pen &d)
{
    d.circle(12, 12, 3.2);
    d.circle(12, 12, 6.4);
    for (int i = 0; i < 8; ++i) {
        d.p->save();
        d.p->translate(12, 12);
        d.p->rotate(i * 45);
        d.p->drawLine(QPointF(0, -6.4), QPointF(0, -9));
        d.p->restore();
    }
}

void drawShield(const Pen &d)
{
    QPainterPath shield(QPointF(12, 3));
    shield.lineTo(20, 6);
    shield.quadTo(20, 17, 12, 21);
    shield.quadTo(4, 17, 4, 6);
    shield.closeSubpath();
    d.p->drawPath(shield);
}

void drawEye(const Pen &d)
{
    QPainterPath eye(QPointF(2, 12));
    eye.quadTo(12, 1, 22, 12);
    eye.quadTo(12, 23, 2, 12);
    d.p->drawPath(eye);
    d.circle(12, 12, 3);
}

bool drawStates(Glyph glyph, const Pen &d)
{
    switch (glyph) {
    case Glyph::Gear: drawGear(d); return true;
    case Glyph::Shield: drawShield(d); return true;
    case Glyph::Eye: drawEye(d); return true;
    case Glyph::Box:
        d.line({ { 3, 8 }, { 12, 3 }, { 21, 8 }, { 21, 17 }, { 12, 21 }, { 3, 17 }, { 3, 8 } });
        d.line({ { 3, 8 }, { 12, 12 }, { 21, 8 } });
        d.line({ { 12, 12 }, { 12, 21 } });
        return true;
    case Glyph::Clock:
        d.circle(12, 12, 9);
        d.line({ { 12, 7 }, { 12, 12 }, { 16, 14 } });
        return true;
    case Glyph::Warn:
        d.line({ { 12, 4 }, { 21, 20 }, { 3, 20 }, { 12, 4 } });
        d.line({ { 12, 10 }, { 12, 14 } });
        d.dot(12, 17);
        return true;
    case Glyph::Lock:
        d.box({ 5, 11, 14, 9 }, 2);
        d.p->drawArc(QRectF(8, 4, 8, 14), 0, 180 * 16);
        return true;
    case Glyph::Check: d.line({ { 5, 13 }, { 10, 17 }, { 19, 7 } }); return true;
    case Glyph::Cross:
        d.line({ { 6, 6 }, { 18, 18 } });
        d.line({ { 18, 6 }, { 6, 18 } });
        return true;
    default: return false;
    }
}

bool drawFiles(Glyph glyph, const Pen &d)
{
    switch (glyph) {
    case Glyph::File:
        d.line({ { 14, 3 }, { 6, 3 }, { 6, 21 }, { 18, 21 }, { 18, 7 }, { 14, 3 } });
        d.line({ { 14, 3 }, { 14, 7 }, { 18, 7 } });
        return true;
    case Glyph::Folder:
        d.line({ { 3, 6 }, { 9, 6 }, { 11, 8 }, { 21, 8 }, { 21, 19 }, { 3, 19 }, { 3, 6 } });
        return true;
    case Glyph::Upload:
        d.line({ { 12, 16 }, { 12, 4 } });
        d.line({ { 7, 9 }, { 12, 4 }, { 17, 9 } });
        d.line({ { 4, 15 }, { 4, 20 }, { 20, 20 }, { 20, 15 } });
        return true;
    case Glyph::List:
        for (const qreal y : { 6.0, 12.0, 18.0 }) {
            d.line({ { 9, y }, { 20, y } });
            d.dot(4.5, y);
        }
        return true;
    case Glyph::Log:
        d.box({ 3, 4, 18, 16 }, 2);
        d.line({ { 7, 9 }, { 10, 12 }, { 7, 15 } });
        d.line({ { 12, 15 }, { 17, 15 } });
        return true;
    default: return false;
    }
}

void drawTools(Glyph glyph, const Pen &d)
{
    switch (glyph) {
    case Glyph::Trash:
        d.line({ { 4, 7 }, { 20, 7 } });
        d.line({ { 6, 7 }, { 7, 20 }, { 17, 20 }, { 18, 7 } });
        d.line({ { 9, 7 }, { 9, 4 }, { 15, 4 }, { 15, 7 } });
        break;
    case Glyph::Edit:
        d.line({ { 4, 20 }, { 5, 15 }, { 16, 4 }, { 20, 8 }, { 9, 19 }, { 4, 20 } });
        break;
    case Glyph::Zoom:
        d.line({ { 8, 10.5 }, { 13, 10.5 } });
        d.line({ { 10.5, 8 }, { 10.5, 13 } });
        [[fallthrough]];
    case Glyph::Search:
        d.circle(10.5, 10.5, 6.5);
        d.line({ { 15.5, 15.5 }, { 20.5, 20.5 } });
        break;
    case Glyph::Expand:
        d.box({ 3, 4, 18, 16 }, 2);
        d.line({ { 3, 9 }, { 21, 9 } });
        break;
    case Glyph::PopOut:
        d.line({ { 12, 5 }, { 5, 5 }, { 5, 19 }, { 19, 19 }, { 19, 12 } });
        d.line({ { 11, 13 }, { 20, 4 } });
        d.line({ { 15, 4 }, { 20, 4 }, { 20, 9 } });
        break;
    case Glyph::Plus:
        d.line({ { 12, 5 }, { 12, 19 } });
        d.line({ { 5, 12 }, { 19, 12 } });
        break;
    case Glyph::Dice:
        d.box({ 4, 4, 16, 16 }, 3);
        for (const qreal at : { 8.5, 12.0, 15.5 })
            d.dot(at, at);
        break;
    case Glyph::Copy:
        d.box({ 9, 9, 11, 11 }, 2);
        d.line({ { 5, 15 }, { 4, 15 }, { 4, 4 }, { 15, 4 }, { 15, 5 } });
        break;
    case Glyph::Dots:
        d.p->setBrush(d.color);
        for (const qreal x : { 5.0, 12.0, 19.0 })
            d.circle(x, 12, 1);
        break;
    default: break;
    }
}

//! @p painter holds the grid.
void draw(QPainter &painter, Glyph glyph, const QColor &color)
{
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(color, kStroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.setBrush(Qt::NoBrush);
    const Pen pen{ &painter, color };
    if (!drawMedia(glyph, pen) && !drawMoves(glyph, pen) && !drawStates(glyph, pen)
        && !drawFiles(glyph, pen))
        drawTools(glyph, pen);
}

class InkEngine : public QIconEngine
{
public:
    InkEngine(Glyph glyph, QPalette::ColorRole ink, QPalette::ColorRole checkedInk)
        : _glyph(glyph)
        , _ink(ink)
        , _checkedInk(checkedInk)
    {
    }

    void paint(QPainter *painter, const QRect &rect, QIcon::Mode mode, QIcon::State state) override
    {
        const qreal side = qMin(rect.width(), rect.height());
        painter->save();
        painter->translate(rect.x() + (rect.width() - side) / 2,
                           rect.y() + (rect.height() - side) / 2);
        painter->scale(side / kGrid, side / kGrid);
        if (mode == QIcon::Disabled)
            painter->setOpacity(painter->opacity() * 0.4);
        const QPalette::ColorRole ink = state == QIcon::On ? _checkedInk : _ink;
        draw(*painter, _glyph, QApplication::palette().color(QPalette::Active, ink));
        painter->restore();
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override
    {
        QPixmap image(size);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        paint(&painter, QRect(QPoint(0, 0), size), mode, state);
        return image;
    }

    QIconEngine *clone() const override { return new InkEngine(_glyph, _ink, _checkedInk); }

private:
    Glyph _glyph;
    QPalette::ColorRole _ink;
    QPalette::ColorRole _checkedInk;
};

} // namespace

QIcon icon(Glyph glyph, const QColor &color, int size)
{
    constexpr int kSharp = 3; // sharp up to a screen at 300 %
    QPixmap pixmap(size * kSharp, size * kSharp);
    pixmap.fill(Qt::transparent);
    {
        QPainter painter(&pixmap);
        painter.scale(size * kSharp / kGrid, size * kSharp / kGrid);
        draw(painter, glyph, color);
    }
    pixmap.setDevicePixelRatio(kSharp);
    return QIcon(pixmap);
}

QIcon inkIcon(Glyph glyph)
{
    return QIcon(new InkEngine(glyph, QPalette::ButtonText, QPalette::ButtonText));
}

QIcon linkIcon(Glyph glyph)
{
    return QIcon(new InkEngine(glyph, QPalette::Link, QPalette::Link));
}

QIcon muteIcon(Glyph glyph)
{
    return QIcon(new InkEngine(glyph, QPalette::PlaceholderText, QPalette::PlaceholderText));
}

QIcon badIcon(Glyph glyph)
{
    return QIcon(new InkEngine(glyph, QPalette::BrightText, QPalette::BrightText));
}

QIcon navIcon(Glyph glyph)
{
    return QIcon(new InkEngine(glyph, QPalette::ButtonText, QPalette::Link));
}

} // namespace queueicons
