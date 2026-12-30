// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
#ifndef HMI_ELIDEDLABEL_H
#define HMI_ELIDEDLABEL_H

#include <QEvent>
#include <QHelpEvent>
#include <QLabel>
#include <QPaintEvent>
#include <QStyle>
#include <QStylePainter>
#include <QToolTip>

//! A hint of one line that never makes its page wider: cut short with an
//! ellipsis where there is no room, and whole in its tool tip then.
class ElidedLabel : public QLabel
{
public:
    using QLabel::QLabel;

    QSize minimumSizeHint() const override { return { 0, QLabel::minimumSizeHint().height() }; }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QStylePainter painter(this);
        const QRect room = contentsRect();
        style()->drawItemText(&painter,
                              room,
                              int(alignment()),
                              palette(),
                              isEnabled(),
                              fontMetrics().elidedText(text(), Qt::ElideRight, room.width()),
                              foregroundRole());
    }

    bool event(QEvent *event) override
    {
        if (event->type() != QEvent::ToolTip || !toolTip().isEmpty()
            || contentsRect().width() >= fontMetrics().horizontalAdvance(text()))
            return QLabel::event(event);
        QToolTip::showText(static_cast<QHelpEvent *>(event)->globalPos(), text(), this);
        return true;
    }
};

#endif // HMI_ELIDEDLABEL_H
