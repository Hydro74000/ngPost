// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "QueueItemDelegate.h"

#include "QueueIcons.h"
#include "QueueTableModel.h"
#include "UiTheme.h"

#include <QAbstractItemView>
#include <QFontInfo>
#include <QHelpEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QToolTip>

#include <utility>

using namespace queue;
using queueicons::Glyph;

namespace
{

constexpr int kPad = 8;        //!< between a cell's edge and what it holds
constexpr int kStateIcon = 16; //!< before the state, in pixels of the design
constexpr int kActiveIcon = 14;
const QString kLinkBefore = QStringLiteral(" · "); //!< before the link that follows a detail
constexpr int kGap = 6;                            //!< between an icon and its text

int scaled(const QFont &font, int pixels)
{
    return qRound(pixels * QFontInfo(font).pixelSize() / 13.0);
}

//! The colour of its state, the only one of its row.
QColor stateColor(const QueueEntry &e)
{
    const uitheme::Colors &c = uitheme::colors();
    if (e.blocked.isBlocked())
        return c.warn;
    if (e.held)
        return c.mute;
    switch (e.lifecycle) {
    case Lifecycle::Prepared: return c.ok;
    case Lifecycle::Queued: return c.mute;
    default: return c.link;
    }
}

Glyph glyphOf(const QueueEntry &e)
{
    if (e.blocked.isBlocked())
        return Glyph::Warn;
    switch (e.lifecycle) {
    case Lifecycle::Posting: return Glyph::Play;
    case Lifecycle::Preparing: return Glyph::Box;
    case Lifecycle::Prepared: return e.held ? Glyph::Hold : Glyph::Check;
    case Lifecycle::Queued: return e.held ? Glyph::Hold : Glyph::Clock;
    default: return Glyph::Gear;
    }
}

bool isSending(const QueueEntry &e)
{
    return e.slot == Slot::Transfer && e.lifecycle == Lifecycle::Posting;
}

void paintGlyph(QPainter *p,
                Glyph glyph,
                const QColor &color,
                const QRect &cell,
                int left,
                int side)
{
    queueicons::icon(glyph, color, side)
        .paint(p, QRect(left, cell.top() + (cell.height() - side) / 2, side, side));
}

void paintState(QPainter *p,
                const QRect &cell,
                const QueueEntry &e,
                const QStyleOptionViewItem &opt)
{
    const QColor color = stateColor(e);
    const int side = scaled(opt.font, kStateIcon);
    const int left = cell.left() + scaled(opt.font, kPad);
    paintGlyph(p, glyphOf(e), color, cell, left, side);
    const QRect text(left + side + scaled(opt.font, kGap),
                     cell.top(),
                     cell.right() - left - side - scaled(opt.font, kGap),
                     cell.height());
    p->setPen(color);
    p->drawText(text,
                Qt::AlignVCenter,
                QFontMetrics(opt.font).elidedText(QueueTableModel::stateText(e),
                                                  Qt::ElideRight,
                                                  text.width()));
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
    return { contentWidth(option, index), scaled(option.font, 35) };
}

bool QueueItemDelegate::showsCancelLink(qint64 postId) const
{
    const PostNowIntent &intent = _model->shownIntent();
    return _cancelLinks && !intent.isNull() && intent.state == PostNowIntent::State::Pending
        && intent.targetPostId == postId && !_summaries.contains(postId);
}

bool QueueItemDelegate::showsResolveLink(const QueueEntry &entry) const
{
    return _resolveLinks && entry.blocked.isBlocked() && _model->domain() == Domain::Session
        && !_summaries.contains(entry.postId);
}

QString QueueItemDelegate::linkText(const QueueEntry &entry) const
{
    if (showsCancelLink(entry.postId))
        return QueueTableModel::cancelLinkText();
    return showsResolveLink(entry) ? QueueTableModel::resolveLinkText(entry.blocked) : QString();
}

int QueueItemDelegate::contentWidth(const QStyleOptionViewItem &opt, const QModelIndex &index) const
{
    const QueueEntry *e = _model->entryAt(index.row());
    if (!e || _summaries.contains(e->postId))
        return QStyledItemDelegate::sizeHint(opt, index).width(); // its row spans the table
    // Each width below is the room paint() leaves around what it draws.
    const QFontMetrics fm(opt.font);
    const int pads = 2 * scaled(opt.font, kPad);
    QFont bold = opt.font;
    bold.setWeight(QFont::DemiBold);
    switch (index.column()) {
    case QueueTableModel::RankColumn:
        return pads
            + std::max(scaled(opt.font, kActiveIcon),
                       fm.horizontalAdvance(QString::number(index.row() + 1)));
    case QueueTableModel::StateColumn:
        return pads + scaled(opt.font, kStateIcon) + scaled(opt.font, kGap)
            + fm.horizontalAdvance(QueueTableModel::stateText(*e)) + 1;
    case QueueTableModel::ProgressColumn: {
        const QString link = linkText(*e);
        const int room = link.isEmpty() ? 0 : fm.horizontalAdvance(kLinkBefore + link) + 2;
        return pads + fm.horizontalAdvance(index.data().toString()) + 1 + room;
    }
    default: {
        const bool active = isSending(*e) && index.column() == QueueTableModel::PostColumn;
        return pads
            + QFontMetrics(active ? bold : opt.font).horizontalAdvance(index.data().toString()) + 1;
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
    const uitheme::Colors &colors = uitheme::colors();
    const QRect cell = opt.rect;
    const bool selected = opt.state & QStyle::State_Selected;
    p->fillRect(cell, selected ? colors.soft : colors.base);
    p->fillRect(QRect(cell.left(), cell.bottom(), cell.width(), 1), colors.line);
    const int pad = scaled(opt.font, kPad);
    const QRect text = cell.adjusted(pad, 0, -pad, 0);
    p->setPen(colors.text);
    const auto draw = [p, &index, &text](Qt::Alignment align, Qt::TextElideMode elide) {
        p->drawText(text,
                    Qt::AlignVCenter | align,
                    QFontMetrics(p->font()).elidedText(index.data().toString(),
                                                       elide,
                                                       text.width()));
    };
    switch (index.column()) {
    case QueueTableModel::RankColumn:
        if (isSending(*e))
            paintGlyph(p,
                       Glyph::Play,
                       colors.link,
                       cell,
                       text.left(),
                       scaled(opt.font, kActiveIcon));
        else // its place behind the post being sent
            p->drawText(text,
                        Qt::AlignVCenter | Qt::AlignLeft,
                        QString::number(index.row() + (_model->isSending() ? 0 : 1)));
        break;
    case QueueTableModel::StateColumn: paintState(p, cell, *e, opt); break;
    case QueueTableModel::ProgressColumn: paintDetail(p, opt, index, *e); break;
    case QueueTableModel::PostColumn:
        if (isSending(*e)) {
            QFont bold = opt.font;
            bold.setWeight(QFont::DemiBold);
            p->setFont(bold);
        }
        draw(Qt::AlignLeft, Qt::ElideMiddle);
        break;
    case QueueTableModel::SizeColumn: draw(Qt::AlignLeft, Qt::ElideRight); break;
    default:
        if (!selected)
            p->setPen(colors.mute);
        draw(Qt::AlignLeft, Qt::ElideRight);
    }
    p->restore();
}

void QueueItemDelegate::paintDetail(QPainter *p,
                                    const QStyleOptionViewItem &opt,
                                    const QModelIndex &index,
                                    const QueueEntry &entry) const
{
    const int pad = scaled(opt.font, kPad);
    QRect text = opt.rect.adjusted(pad, 0, -pad, 0);
    const QRect link = linkRect(opt, index);
    const QFontMetrics fm(opt.font);
    if (!link.isNull())
        text.setRight(link.left() - fm.horizontalAdvance(kLinkBefore));
    p->drawText(text,
                Qt::AlignVCenter,
                fm.elidedText(index.data().toString(), Qt::ElideRight, text.width()));
    if (link.isNull())
        return;
    p->drawText(QRect(text.right(), text.top(), link.left() - text.right(), text.height()),
                Qt::AlignVCenter | Qt::AlignRight,
                kLinkBefore);
    p->setPen(uitheme::colors().link);
    p->drawText(link, Qt::AlignVCenter | Qt::AlignLeft, linkText(entry));
}

QRect QueueItemDelegate::linkRect(const QStyleOptionViewItem &option,
                                  const QModelIndex &index) const
{
    const QueueEntry *e = _model->entryAt(index.row());
    const QString link = e && index.column() == QueueTableModel::ProgressColumn ? linkText(*e)
                                                                                : QString();
    if (link.isEmpty())
        return {};
    // Right after the detail, which gives way to it in a narrow column.
    const int pad = scaled(option.font, kPad);
    const QRect cell = option.rect.adjusted(pad, 0, -pad, 0);
    const QFontMetrics fm(option.font);
    const int width = std::min(cell.width(), fm.horizontalAdvance(link) + 2);
    const int detail = fm.horizontalAdvance(index.data().toString() + kLinkBefore);
    const int left = std::min(cell.left() + detail, cell.right() - width + 1);
    return { left, cell.top(), width, cell.height() };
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
        const QRect link = linkRect(option, index);
        if (mouse->button() == Qt::LeftButton && !link.isNull()
            && link.contains(mouse->position().toPoint())) {
            const qint64 post = _model->postIdAt(index.row());
            if (!showsCancelLink(post)) { // a blocked post's own link
                if (type != QEvent::MouseButtonRelease)
                    _pressedBlocked = post;
                else if (std::exchange(_pressedBlocked, 0) == post)
                    emit resolveClicked(post);
                return true;
            }
            // Pressed then released on it: the one shown at the press, never
            // one that came meanwhile (review 163.4). A double click's second
            // press is a press too (166.1).
            if (type != QEvent::MouseButtonRelease)
                _pressedIntent = _model->shownIntent().intentId;
            else if (!_pressedIntent.isEmpty())
                emit cancelPostNowClicked(post, std::exchange(_pressedIntent, QString()));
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
    const QRect link = showsCancelLink(_model->postIdAt(index.row())) ? linkRect(option, index)
                                                                      : QRect();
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
    const uitheme::Colors &colors = uitheme::colors();
    p->fillRect(opt.rect, colors.window);
    p->fillRect(QRect(opt.rect.left(), opt.rect.bottom(), opt.rect.width(), 1), colors.line);
    const int side = scaled(opt.font, kActiveIcon);
    const int left = opt.rect.left() + scaled(opt.font, kPad);
    paintGlyph(p, Glyph::Right, colors.mute, opt.rect, left, side);
    p->setPen(colors.mute);
    const QRect text = opt.rect.adjusted(scaled(opt.font, kPad + kGap) + side, 0, -kPad, 0);
    p->drawText(text,
                Qt::AlignVCenter | Qt::AlignLeft,
                QFontMetrics(opt.font).elidedText(summary, Qt::ElideRight, text.width()));
    if (current) {
        p->setRenderHint(QPainter::Antialiasing, false);
        p->setPen(QPen(colors.link, 2));
        p->setBrush(Qt::NoBrush);
        p->drawRect(opt.rect.adjusted(1, 1, -1, -1));
    }
    p->restore();
}
