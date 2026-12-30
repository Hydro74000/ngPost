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
#include "queue/QueueEta.h"
#include "queue/QueueExecutor.h"

#include <QAbstractTableModel>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QSet>
#include <QMimeData>
#include <QPointer>

#include <functional>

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
        StateColumn,
        ProgressColumn,
        SizeColumn,
        OriginColumn,
        AddedColumn,
        ColumnCount
    };
    enum Role {
        PostIdRole = Qt::UserRole + 1,
        PercentRole
    };
    //! What a progress tick changes in a row: its text, its tooltip and its
    //! bar, never its state (lot C7b.7c).
    static QList<int> liveRoles() { return { Qt::DisplayRole, Qt::ToolTipRole, PercentRole }; }
    //! A dataChanged told for a progress tick only: no filter, fold or command
    //! depends on it. Empty roles say everything changed.
    static bool isLiveOnly(const QList<int> &roles) { return roles == liveRoles(); }

    //! Live figures of an entry, for display only.
    struct Live
    {
        int percent = -1;
        qint64 bytesPerSecond = 0;
        queue::PrepStep step = queue::PrepStep::Compress;
        bool transfer = false; //!< the percentage is the upload's, not a step's
        QString runId;         //!< the attempt measured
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
    //! The domain shown: this session, or the posts not restored (lot C7b.3).
    void setDomain(queue::Domain domain);
    //! Its names in the language of the moment: headers and rows drawn again.
    void retranslate();
    queue::Domain domain() const { return _domain; }
    const queue::QueueEntry *entryAt(int row) const;
    qint64 postIdAt(int row) const;
    int rowOf(qint64 postId) const;
    Live live(qint64 postId) const { return _live.value(postId); }
    //! The upload percentage measured for @p entry's attempt; -1 when none
    //! was, or only for an earlier one (review 158).
    int transferPercent(const queue::QueueEntry &entry) const;
    //! Its transfer manifest is engaged: an earlier attempt engaged it, or
    //! this one did, told or not yet. Stopped or removed, it stays resumable
    //! from the history (reviews 158, 164.1).
    bool resumable(const queue::QueueEntry &entry) const
    {
        return entry.transferManifestEngaged || _startedRuns.contains(entry.runId)
            || (_executor && _executor->transferManifestEngaged(entry.postId, entry.runId));
    }
    //! Time left of an entry running, by what was measured of it (lot C7b.7).
    queue::QueueEta::Seconds entryLeft(const queue::QueueEntry &entry) const
    {
        return _eta.entryLeft(entry, _clock.elapsed());
    }
    //! Time left of the session queue in @p session, held and blocked left out.
    queue::QueueEta::Total queueLeft(const QList<queue::QueueEntry> &session) const
    {
        return _eta.queueLeft(session, _clock.elapsed());
    }
    //! Its attempt sends no more: its time left is said no more (review 194.1).
    bool sendingStopped(const queue::QueueEntry &entry) const { return _eta.sendingStopped(entry); }
    //! "%1 left" of a duration as QueueEta::text() writes it: rows, bottom bar.
    static QString leftText(const QString &duration) { return tr("%1 left").arg(duration); }
    //! The "post now" the rows show, null outside this session (review 158).
    const queue::PostNowIntent &shownIntent() const { return _intent; }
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
    //! The link that cancels a pending "post now", on its row, and its tooltip.
    static QString cancelLinkText() { return tr("Cancel"); }
    static QString cancelLinkTip();
    //! The link that opens what unblocks a post, on its row.
    static QString resolveLinkText(const queue::BlockReason &reason);
    //! The first row is a post being sent: the others are ranked behind it.
    bool isSending() const;
    QString detailText(const queue::QueueEntry &entry) const;
    //! What the target of a pending "post now" waits for (review 158 Q5).
    QString postNowText(const queue::QueueEntry &entry) const;
    //! The posts a drag of this view's rows carries; none for anything else.
    static QList<qint64> draggedIds(const QMimeData *data);
    //! Whether rows dragged may drop at a row, asked where Qt's drop would
    //! take them (lot C7b.6c).
    using DropCheck =
        std::function<bool(const QList<qint64> &ids, int row, const queue::QueueView &seen)>;
    void setDropCheck(DropCheck check) { _dropCheck = std::move(check); }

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
    //! The executor measured something running: the times left may change.
    void measured();

private:
    void scheduleRefresh();
    void connectExecutor(queue::QueueExecutor *executor);
    //! Live figures of posts gone or on another attempt, forgotten.
    void forgetEndedRuns();
    void onTransferStopped(qint64 postId, const QString &runId);
    void onProgress(qint64 postId, int percent, qint64 bytesPerSecond, qint64 remainingBytes);
    void onStepProgress(qint64 postId, queue::PrepStep step, int percent);
    //! A tick: its row's live roles, said as such (lot C7b.7c).
    void updateRow(qint64 postId);
    //! The rows' ids or order changed: rowOf() reads them again, once.
    void rowsReshaped() { _rowIndexValid = false; }
    void removeRowsGone(const QSet<qint64> &kept);
    void reorderRowsKept(const QList<queue::QueueEntry> &next);
    void insertRowsNew(const QList<queue::QueueEntry> &next);
    //! The intent and the pause, as the rows show them.
    void takeQueueState();

    queue::PostQueue *_queue;
    QList<queue::QueueEntry> _rows;
    mutable QHash<qint64, int> _rowIndex; //!< row of each post id, while valid
    mutable bool _rowIndexValid = false;
    queue::QueueView _view;
    QHash<qint64, Live> _live;
    queue::QueueEta _eta;                     //!< fed with the same figures, forgotten with them
    QElapsedTimer _clock;                     //!< the time the estimates go by
    QSet<QString> _startedRuns;               //!< attempts whose transfer really started
    QPointer<queue::QueueExecutor> _executor; //!< asked what its transfers engaged
    queue::PostNowIntent _intent;
    bool _paused = false;
    queue::Domain _domain = queue::Domain::Session;
    bool _refreshScheduled = false;
    bool _reorderEnabled = true;
    bool _fileDropsEnabled = true;
    DropCheck _dropCheck;
    int dropRow(int row, const QModelIndex &parent) const;
};

#endif // HMI_QUEUETABLEMODEL_H
