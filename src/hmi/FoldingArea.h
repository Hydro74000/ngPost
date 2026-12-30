// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What is folded out in a page: as tall as what it holds while there is room,
// scrolled rather than pushing the window's bottom out of the screen.
//
//========================================================================

#ifndef HMI_FOLDINGAREA_H
#define HMI_FOLDINGAREA_H

#include <QEvent>
#include <QScrollArea>

class FoldingArea : public QScrollArea
{
public:
    explicit FoldingArea(QWidget *parent = nullptr)
        : QScrollArea(parent)
    {
        setFrameShape(QFrame::NoFrame);
        setWidgetResizable(true);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    }

    QSize sizeHint() const override { return widget() ? widget()->sizeHint() : QSize(); }
    QSize minimumSizeHint() const override
    {
        if (!widget())
            return {};
        const QSize least = widget()->minimumSizeHint();
        return { least.width(), qMin(least.height(), fontMetrics().height() * 4) };
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched == widget() && event->type() == QEvent::LayoutRequest)
            updateGeometry();
        return QScrollArea::eventFilter(watched, event);
    }
};

#endif // HMI_FOLDINGAREA_H
