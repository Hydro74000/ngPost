// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Table model of the queue manager (plan_queue.md §4.3). It shows one
// domain of a PostQueue and remembers the revisions it displayed, so a
// command issued from the view is checked against what the user saw.
// Live progress comes from the QueueExecutor and is never used to decide.
//
//========================================================================

#ifndef HMI_QUEUETABLEMODEL_H
#define HMI_QUEUETABLEMODEL_H

#include "queue/PostQueue.h"
#include "queue/QueueExecutor.h"

#include <QAbstractTableModel>
#include <QHash>
#include <QList>
#include <QMimeData>

#include <utility>

//! Rows dragged out of the queue's view, with the queue as it was shown when
//! the drag began (lot C7b.1).
class RowsMimeData : public QMimeData
{
public:
    explicit RowsMimeData(queue::QueueView shown)
        : seen(std::move(shown))
    {
    }
    const queue::QueueView seen;
};

class QueueTableModel : public QAbstractTableModel
{
    Q_OBJECT

public:
    enum Column {
        RankColumn,
        PostColumn,
        OriginColumn,
        StateColumn,
        ProgressColumn,
        SizeColumn,
        AddedColumn,
        ColumnCount
    };
    enum Role {
        PostIdRole = Qt::UserRole + 1,
        PercentRole
    };

    //! Live figures of an entry, for display only.
    struct Live
    {
        int percent = -1;
        qint64 bytesPerSecond = 0;
        queue::PrepStep step = queue::PrepStep::Compress;
    };

    QueueTableModel(queue::PostQueue *queue,
                    queue::QueueExecutor *executor,
                    QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    Qt::DropActions supportedDropActions() const override;
    QStringList mimeTypes() const override;
    QMimeData *mimeData(const QModelIndexList &indexes) const override;
    bool canDropMimeData(const QMimeData *data,
                         Qt::DropAction action,
                         int row,
                         int column,
                         const QModelIndex &parent) const override;
    bool dropMimeData(const QMimeData *data,
                      Qt::DropAction action,
                      int row,
                      int column,
                      const QModelIndex &parent) override;

    const queue::QueueView &shownView() const { return _view; }
    const queue::QueueEntry *entryAt(int row) const;
    qint64 postIdAt(int row) const;
    int rowOf(qint64 postId) const;
    Live live(qint64 postId) const { return _live.value(postId); }
    queue::PostQueue *queue() const { return _queue; }
    //! Drag and drop reorders only when nothing is filtered out.
    void setReorderEnabled(bool enabled) { _reorderEnabled = enabled; }
    //! Files dropped from outside make posts (off until they can, lot C7a).
    void setFileDropsEnabled(bool enabled) { _fileDropsEnabled = enabled; }

    // Texts shared with the delegate and the panel (translated).
    static QString stateText(const queue::QueueEntry &entry);
    static QString originText(const queue::QueueEntry &entry);
    static QString blockText(const queue::BlockReason &reason);
    //! What a block's parameters tell, for a tooltip or a dialog; empty when
    //! they tell nothing more (lot C7a.2).
    static QString blockDetail(const queue::BlockReason &reason);
    static QString sizeText(qint64 bytes);
    QString detailText(const queue::QueueEntry &entry) const;

    //! While a mouse gesture selects rows, Qt selects from where it was
    //! pressed: no row is removed, moved or added meanwhile; the refresh held
    //! back runs once it ends (review 115.2).
    void holdRefresh(bool held);

public slots:
    void refresh();

signals:
    //! Rows dropped at targetRow, as the queue was when their drag began.
    void moveRequested(const QList<qint64> &ids, int targetRow, const queue::QueueView &seen);
    void filesDropped(const QStringList &paths);
    //! Around rows removed, moved and inserted by one refresh: the panel keeps
    //! the post at the top of its view there (lot C7b.1).
    void rowsAboutToShift();
    void rowsShifted();

private:
    void scheduleRefresh();
    void onProgress(qint64 postId, int percent, qint64 bytesPerSecond);
    void onStepProgress(qint64 postId, queue::PrepStep step, int percent);
    void updateRow(qint64 postId);
    void removeRowsGone(const QSet<qint64> &kept);
    void reorderRowsKept(const QList<queue::QueueEntry> &next);
    void insertRowsNew(const QList<queue::QueueEntry> &next);

    queue::PostQueue *_queue;
    QList<queue::QueueEntry> _rows;
    queue::QueueView _view;
    QHash<qint64, Live> _live;
    bool _refreshScheduled = false;
    bool _refreshHeld = false;    //!< a mouse gesture is going on in the view
    bool _refreshPending = false; //!< a refresh it held back
    bool _reorderEnabled = true;
    bool _fileDropsEnabled = true;
};

#endif // HMI_QUEUETABLEMODEL_H
