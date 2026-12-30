// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
#ifndef HMI_ELIDEDLABEL_H
#define HMI_ELIDEDLABEL_H

#include <QEvent>
#include <QHelpEvent>
#include <QLabel>
#include <QPaintEvent>
#include <QPushButton>
#include <QStyle>
#include <QStyleOptionButton>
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

//! The same for a button of one line: it keeps room for its first words.
class ElidedButton : public QPushButton
{
public:
    explicit ElidedButton(QWidget *parent = nullptr)
        : QPushButton(parent)
    {
        // A button is never narrower than its words otherwise.
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }

    QSize minimumSizeHint() const override
    {
        const QSize whole = QPushButton::sizeHint();
        const int words = fontMetrics().horizontalAdvance(text());
        const int kept = qMin(words, fontMetrics().averageCharWidth() * 16);
        return { whole.width() - words + kept, whole.height() };
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QStylePainter painter(this);
        QStyleOptionButton option;
        initStyleOption(&option);
        option.text = _shownText();
        painter.drawControl(QStyle::CE_PushButton, option);
    }

    bool event(QEvent *event) override
    {
        if (event->type() != QEvent::ToolTip || !toolTip().isEmpty() || _shownText() == text())
            return QPushButton::event(event);
        QToolTip::showText(static_cast<QHelpEvent *>(event)->globalPos(), text(), this);
        return true;
    }

private:
    //! What the whole size has around the words (icon, padding) is kept.
    QString _shownText() const
    {
        const int words = fontMetrics().horizontalAdvance(text());
        const int room = width() - (QPushButton::sizeHint().width() - words);
        return room >= words ? text() : fontMetrics().elidedText(text(), Qt::ElideRight, room);
    }
};

#endif // HMI_ELIDEDLABEL_H
