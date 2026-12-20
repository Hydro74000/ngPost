// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "QueueItemDelegate.h"

#include "QueueIcons.h"
#include "QueueTableModel.h"

#include <QAbstractItemView>
#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QToolTip>

#include <utility>

using namespace queue;
using queueicons::Glyph;

namespace
{

struct Tone
{
    QColor fg;
    QColor tint;
};

QColor mix(const QColor &a, const QColor &b, double t)
{
    return QColor::fromRgbF(static_cast<float>(a.redF() * (1 - t) + b.redF() * t),
                            static_cast<float>(a.greenF() * (1 - t) + b.greenF() * t),
                            static_cast<float>(a.blueF() * (1 - t) + b.blueF() * t));
}

QColor hueOf(const QueueEntry &e)
{
    if (e.blocked.isBlocked())
        return QColor(0xc2, 0x41, 0x0c);
    switch (e.lifecycle) {
    case Lifecycle::Posting: return QColor(0x1f, 0x6f, 0xbf);
    case Lifecycle::Preparing: return QColor(0x7a, 0x43, 0xc0);
    case Lifecycle::Prepared: return QColor(0x23, 0x80, 0x4e);
    case Lifecycle::Finalizing: return QColor(0x4f, 0x53, 0xc2);
    case Lifecycle::Quiescing:
    case Lifecycle::Recovering: return QColor(0x8a, 0x6d, 0x00);
    case Lifecycle::Queued: return e.held ? QColor(0x5b, 0x6b, 0x82) : QColor(0x55, 0x5d, 0x6b);
    }
    return QColor(0x55, 0x5d, 0x6b);
}

Tone toneOf(const QueueEntry &e, const QPalette &palette)
{
    const QColor hue = hueOf(e);
    const QColor base = palette.color(QPalette::Base);
    if (palette.color(QPalette::Window).lightness() < 128)
        return { hue.lighter(170), mix(base, hue, 0.30) };
    return { hue.darker(110), mix(base, hue, 0.12) };
}

Glyph glyphOf(const QueueEntry &e)
{
    if (e.blocked.isBlocked())
        return Glyph::Warn;
    switch (e.lifecycle) {
    case Lifecycle::Posting: return Glyph::Play;
    case Lifecycle::Preparing: return Glyph::Gear;
    case Lifecycle::Prepared: return e.held ? Glyph::Pause : Glyph::Box;
    case Lifecycle::Queued: return e.held ? Glyph::Pause : Glyph::Clock;
    default: return Glyph::Lock;
    }
}

bool isBusy(const QueueEntry &e)
{
    return e.lifecycle == Lifecycle::Quiescing || e.lifecycle == Lifecycle::Finalizing
        || e.lifecycle == Lifecycle::Recovering;
}

void paintChip(QPainter *p, const QRect &cell, const QueueEntry &e, const QStyleOptionViewItem &opt)
{
    const Tone tone = toneOf(e, opt.palette);
    QFont font = opt.font;
    font.setWeight(QFont::DemiBold);
    const QFontMetrics fm(font);
    const QString text = QueueTableModel::stateText(e);
    const int h = fm.height() + 4;
    const QRect chip(cell.left() + 6,
                     cell.center().y() - h / 2,
                     12 + 14 + 5 + fm.horizontalAdvance(text) + 10,
                     h);
    p->setPen(QPen(tone.fg, 1));
    p->setBrush(tone.tint);
    p->drawRoundedRect(chip, h / 2.0, h / 2.0);
    queueicons::icon(glyphOf(e), tone.fg, 12)
        .paint(p, QRect(chip.left() + 9, chip.center().y() - 6, 12, 12));
    p->setFont(font);
    p->setPen(tone.fg);
    p->drawText(chip.adjusted(26, 0, -2, 0), Qt::AlignVCenter, text);
}

void paintRank(QPainter *p,
               const QRect &cell,
               const QueueEntry &e,
               int rank,
               const QColor &fg,
               bool selected)
{
    if (e.slot == Slot::Transfer && e.lifecycle == Lifecycle::Posting) {
        queueicons::icon(Glyph::Play, selected ? fg : hueOf(e), 12)
            .paint(p, QRect(cell.left() + 10, cell.center().y() - 6, 12, 12));
    } else if (isBusy(e)) {
        queueicons::icon(Glyph::Lock, fg, 12)
            .paint(p, QRect(cell.left() + 10, cell.center().y() - 6, 12, 12));
    } else {
        p->setPen(Qt::NoPen);
        p->setBrush(mix(fg, QColor(Qt::gray), 0.5));
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 2; ++x)
                p->drawEllipse(QPointF(cell.left() + 13 + x * 4.5,
                                       cell.center().y() - 4.5 + y * 4.5),
                               1.3,
                               1.3);
    }
    p->setPen(fg);
    p->drawText(cell.adjusted(0, 0, -8, 0),
                Qt::AlignVCenter | Qt::AlignRight,
                QString::number(rank));
}

void paintBar(QPainter *p,
              const QRect &cell,
              int percent,
              const QColor &color,
              const QString &text,
              const QColor &fg)
{
    // Never past its cell, which a link may follow (review 170.4).
    const int length = std::clamp(cell.width() - 12, 0, 110);
    const QRect bar(cell.left() + 6, cell.center().y() - 3, length, 7);
    p->setPen(Qt::NoPen);
    p->setBrush(mix(fg, QColor(Qt::gray), 0.75));
    p->drawRoundedRect(bar, 3.5, 3.5);
    p->setBrush(color);
    p->drawRoundedRect(
        QRect(bar.left(), bar.top(), bar.width() * std::clamp(percent, 0, 100) / 100, bar.height()),
        3.5,
        3.5);
    p->setPen(fg);
    const QRect textRect(bar.right() + 10,
                         cell.top(),
                         std::max(0, cell.width() - length - 16),
                         cell.height());
    p->drawText(textRect,
                Qt::AlignVCenter,
                QFontMetrics(p->font()).elidedText(text, Qt::ElideRight, textRect.width()));
}

} // namespace

QueueItemDelegate::QueueItemDelegate(QueueTableModel *model, QObject *parent)
    : QStyledItemDelegate(parent)
    , _model(model)
{
}

QSize QueueItemDelegate::sizeHint(const QStyleOptionViewItem &option,
                                  const QModelIndex &index) const
{
    // The width is what a double click on a column's edge fits it to.
    return { contentWidth(option, index), QFontMetrics(option.font).height() + 14 };
}

bool QueueItemDelegate::showsCancelLink(qint64 postId) const
{
    const PostNowIntent &intent = _model->shownIntent();
    return _cancelLinks && !intent.isNull() && intent.state == PostNowIntent::State::Pending
        && intent.targetPostId == postId && !_summaries.contains(postId);
}

int QueueItemDelegate::contentWidth(const QStyleOptionViewItem &opt, const QModelIndex &index) const
{
    const QueueEntry *e = _model->entryAt(index.row());
    if (!e || _summaries.contains(e->postId))
        return QStyledItemDelegate::sizeHint(opt, index).width(); // its row spans the table
    // Each width below is the room paint() leaves around what it draws.
    const QFontMetrics fm(opt.font);
    QFont bold = opt.font;
    bold.setWeight(QFont::DemiBold);
    switch (index.column()) {
    case QueueTableModel::RankColumn: // icon or grip at 10..22, the rank 8 from the right
        return 10 + 12 + 6 + fm.horizontalAdvance(QString::number(index.row() + 1)) + 8;
    case QueueTableModel::StateColumn: // the chip, 6 from the left, as paintChip() draws it
        return 6 + 12 + 14 + 5
            + QFontMetrics(bold).horizontalAdvance(QueueTableModel::stateText(*e)) + 10 + 6;
    case QueueTableModel::ProgressColumn: {
        int link = 0;
        if (showsCancelLink(e->postId)) {
            QFont underlined = opt.font;
            underlined.setUnderline(true);
            link = QFontMetrics(underlined).horizontalAdvance(QueueTableModel::cancelLinkText()) + 2
                + 8;
        }
        const int detail = fm.horizontalAdvance(index.data().toString()) + 1;
        const bool bar = index.data(QueueTableModel::PercentRole).toInt() >= 0
            && (e->lifecycle == Lifecycle::Posting || e->lifecycle == Lifecycle::Preparing);
        return (bar ? 110 + 16 : 8 + 6) + detail + link; // paintBar(): its bar is 110 at most
    }
    default: {
        const bool active = e->slot == Slot::Transfer
            && index.column() == QueueTableModel::PostColumn;
        return 8 + QFontMetrics(active ? bold : opt.font).horizontalAdvance(index.data().toString())
            + 1 + 6;
    }
    }
}

void QueueItemDelegate::paint(QPainter *p,
                              const QStyleOptionViewItem &opt,
                              const QModelIndex &index) const
{
    const QueueEntry *e = _model->entryAt(index.row());
    if (!e)
        return;
    if (const auto summary = _summaries.constFind(e->postId); summary != _summaries.cend()) {
        // Its row spans the table (lot C7b.5); the current row, whichever of
        // its cells is current, says so for the keys that unfold it (139.6).
        const auto *view = qobject_cast<const QAbstractItemView *>(opt.widget);
        paintSummary(p, opt, *summary, view && view->currentIndex().row() == index.row());
        return;
    }
    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    const bool selected = opt.state & QStyle::State_Selected;
    const QPalette &pal = opt.palette;
    const QRect cell = opt.rect;
    const bool active = e->slot == Slot::Transfer;
    QColor bg = active ? toneOf(*e, pal).tint : pal.color(QPalette::Base);
    if (selected)
        bg = pal.color(QPalette::Active, QPalette::Highlight);
    p->fillRect(cell, bg);
    if (index.column() == QueueTableModel::RankColumn && (active || e->blocked.isBlocked()))
        p->fillRect(QRect(cell.left(), cell.top(), 4, cell.height()), hueOf(*e));
    const QColor fg = selected ? pal.color(QPalette::Active, QPalette::HighlightedText)
        : e->held              ? pal.color(QPalette::Disabled, QPalette::Text)
                               : pal.color(QPalette::Text);
    const QRect text = cell.adjusted(8, 0, -6, 0);
    p->setPen(fg);

    switch (index.column()) {
    case QueueTableModel::RankColumn: paintRank(p, cell, *e, index.row() + 1, fg, selected); break;
    case QueueTableModel::StateColumn: paintChip(p, cell, *e, opt); break;
    case QueueTableModel::ProgressColumn: {
        const int percent = index.data(QueueTableModel::PercentRole).toInt();
        const QString detail = index.data().toString();
        // The link at the right end, the details before it (review 158 Q5).
        const QRect link = cancelRect(opt, index);
        const int room = link.isNull() ? 0 : link.width() + 8;
        if (percent >= 0
            && (e->lifecycle == Lifecycle::Posting || e->lifecycle == Lifecycle::Preparing))
            paintBar(p, cell.adjusted(0, 0, -room, 0), percent, hueOf(*e), detail, fg);
        else {
            const QRect left = text.adjusted(0, 0, -room, 0);
            p->setPen(e->blocked.isBlocked() && !selected ? toneOf(*e, pal).fg : fg);
            p->drawText(left,
                        Qt::AlignVCenter,
                        QFontMetrics(opt.font).elidedText(detail, Qt::ElideRight, left.width()));
        }
        if (!link.isNull()) {
            QFont font = opt.font;
            font.setUnderline(true);
            p->setFont(font);
            p->setPen(selected ? fg : pal.color(QPalette::Link));
            p->drawText(link, Qt::AlignVCenter | Qt::AlignRight, QueueTableModel::cancelLinkText());
        }
        break;
    }
    default: {
        QFont font = opt.font;
        if (active && index.column() == QueueTableModel::PostColumn)
            font.setWeight(QFont::DemiBold);
        p->setFont(font);
        const Qt::Alignment align = index.column() == QueueTableModel::SizeColumn ? Qt::AlignRight
                                                                                  : Qt::AlignLeft;
        const Qt::TextElideMode elide = index.column() == QueueTableModel::PostColumn
            ? Qt::ElideMiddle
            : Qt::ElideRight;
        p->drawText(text,
                    Qt::AlignVCenter | align,
                    QFontMetrics(font).elidedText(index.data().toString(), elide, text.width()));
    }
    }
    p->restore();
}

QRect QueueItemDelegate::cancelRect(const QStyleOptionViewItem &option,
                                    const QModelIndex &index) const
{
    const QueueEntry *e = _model->entryAt(index.row());
    if (!e || index.column() != QueueTableModel::ProgressColumn || !showsCancelLink(e->postId))
        return {};
    QFont font = option.font;
    font.setUnderline(true);
    const QRect cell = option.rect.adjusted(8, 0, -6, 0);
    const int width = std::min(
        cell.width(),
        QFontMetrics(font).horizontalAdvance(QueueTableModel::cancelLinkText()) + 2);
    return { cell.right() - width + 1, cell.top(), width, cell.height() };
}

bool QueueItemDelegate::editorEvent(QEvent *event,
                                    QAbstractItemModel *model,
                                    const QStyleOptionViewItem &option,
                                    const QModelIndex &index)
{
    // A left click on the link cancels. The view sends it the link's
    // presses, double clicks and releases alone, never to Qt (166.2).
    const auto type = event->type();
    if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonRelease
        || type == QEvent::MouseButtonDblClick) {
        const auto *mouse = static_cast<QMouseEvent *>(event);
        const QRect link = cancelRect(option, index);
        if (mouse->button() == Qt::LeftButton && !link.isNull()
            && link.contains(mouse->position().toPoint())) {
            // Pressed then released on it: the one shown at the press, never
            // one that came meanwhile (review 163.4). A double click's second
            // press is a press too (166.1).
            if (type != QEvent::MouseButtonRelease)
                _pressedIntent = _model->shownIntent().intentId;
            else if (!_pressedIntent.isEmpty())
                emit cancelPostNowClicked(_model->postIdAt(index.row()),
                                          std::exchange(_pressedIntent, QString()));
            return true;
        }
    }
    return QStyledItemDelegate::editorEvent(event, model, option, index);
}

bool QueueItemDelegate::helpEvent(QHelpEvent *event,
                                  QAbstractItemView *view,
                                  const QStyleOptionViewItem &option,
                                  const QModelIndex &index)
{
    const QRect link = cancelRect(option, index);
    if (event->type() == QEvent::ToolTip && !link.isNull() && link.contains(event->pos())) {
        // Its rectangle is the viewport's, as the pointer's moves (170.3).
        QToolTip::showText(event->globalPos(),
                           QueueTableModel::cancelLinkTip(),
                           view->viewport(),
                           link);
        return true;
    }
    return QStyledItemDelegate::helpEvent(event, view, option, index);
}

void QueueItemDelegate::paintSummary(QPainter *p,
                                     const QStyleOptionViewItem &opt,
                                     const QString &summary,
                                     bool current) const
{
    // A folded run: one quiet row, a disclosure arrow, never a selection.
    p->save();
    const QPalette &pal = opt.palette;
    p->fillRect(opt.rect, pal.color(QPalette::AlternateBase));
    const QColor fg = pal.color(QPalette::Text);
    const int side = opt.rect.height() / 3;
    const QPoint at(opt.rect.left() + 14, opt.rect.center().y());
    p->setRenderHint(QPainter::Antialiasing);
    p->setPen(Qt::NoPen);
    p->setBrush(fg);
    p->drawPolygon(QPolygon({ at + QPoint(-side / 2, -side / 2),
                              at + QPoint(side / 2, 0),
                              at + QPoint(-side / 2, side / 2) }));
    QFont font = opt.font;
    font.setItalic(true);
    p->setFont(font);
    p->setPen(fg);
    const QRect text = opt.rect.adjusted(28, 0, -8, 0);
    p->drawText(text,
                Qt::AlignVCenter | Qt::AlignLeft,
                QFontMetrics(font).elidedText(summary, Qt::ElideRight, text.width()));
    if (current) {
        p->setRenderHint(QPainter::Antialiasing, false);
        p->setPen(QPen(pal.color(QPalette::Active, QPalette::Highlight), 2));
        p->setBrush(Qt::NoBrush);
        p->drawRect(opt.rect.adjusted(1, 1, -1, -1));
    }
    p->restore();
}
