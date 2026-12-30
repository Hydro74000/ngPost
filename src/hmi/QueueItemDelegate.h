// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Paints the rows of the queue manager (plan_queue.md §4.3): the rank, the state as
// an icon and a text in its colour (never the colour alone), how far the post
// is or why it is blocked, with the link that answers it.
//
//========================================================================

#ifndef HMI_QUEUEITEMDELEGATE_H
#define HMI_QUEUEITEMDELEGATE_H

#include <QHash>
#include <QStyledItemDelegate>

class QueueTableModel;
namespace queue
{
struct QueueEntry;
}

class QueueItemDelegate : public QStyledItemDelegate
{
    Q_OBJECT

public:
    explicit QueueItemDelegate(QueueTableModel *model, QObject *parent = nullptr);

    void paint(QPainter *painter,
               const QStyleOptionViewItem &option,
               const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    //! The rows summing up a folded run of Auto posts, by the post whose row
    //! they take, with what they say (lot C7b.5).
    void setSummaries(const QHash<qint64, QString> &summaries) { _summaries = summaries; }
    //! The "Cancel" link on the row of a pending "post now", where that
    //! command is offered (review 158 Q5).
    void setCancelLinks(bool shown) { _cancelLinks = shown; }
    //! The link on a blocked post's row that opens what resolves it.
    void setResolveLinks(bool shown) { _resolveLinks = shown; }
    //! Where the link of @p index's cell is drawn; null when it has none.
    QRect linkRect(const QStyleOptionViewItem &option, const QModelIndex &index) const;
    //! A left press begins, or a release ends, a gesture anywhere in the view,
    //! on a row or not: a press on the link is remembered for that gesture
    //! only (review 164.2).
    void forgetPress()
    {
        _pressedIntent.clear();
        _pressedBlocked = 0;
    }
    //! The left button went down on the link, and is not up yet.
    bool linkPressed() const { return !_pressedIntent.isEmpty() || _pressedBlocked; }

signals:
    //! @p intentId: the "post now" its row showed when the link was pressed.
    void cancelPostNowClicked(qint64 postId, const QString &intentId);
    void resolveClicked(qint64 postId);

protected:
    bool editorEvent(QEvent *event,
                     QAbstractItemModel *model,
                     const QStyleOptionViewItem &option,
                     const QModelIndex &index) override;
    bool helpEvent(QHelpEvent *event,
                   QAbstractItemView *view,
                   const QStyleOptionViewItem &option,
                   const QModelIndex &index) override;

private:
    //! Whether the row of @p postId shows the "Cancel" link.
    bool showsCancelLink(qint64 postId) const;
    bool showsResolveLink(const queue::QueueEntry &entry) const;
    //! What the link of its row says, empty for none.
    QString linkText(const queue::QueueEntry &entry) const;
    //! How far it is, or what it waits for, then the link of its row.
    void paintDetail(QPainter *painter,
                     const QStyleOptionViewItem &option,
                     const QModelIndex &index,
                     const queue::QueueEntry &entry) const;
    //! The width @p index's cell needs for all that paint() draws in it, so
    //! that fitting a column to its contents cuts nothing short.
    int contentWidth(const QStyleOptionViewItem &option, const QModelIndex &index) const;
    void paintSummary(QPainter *painter,
                      const QStyleOptionViewItem &option,
                      const QString &summary,
                      bool current) const;

    QueueTableModel *_model;
    QHash<qint64, QString> _summaries;
    bool _cancelLinks = false;
    bool _resolveLinks = false;
    qint64 _pressedBlocked = 0; //!< the blocked post whose link is pressed
    QString _pressedIntent; //!< shown when its link was pressed, until released
};

#endif // HMI_QUEUEITEMDELEGATE_H
