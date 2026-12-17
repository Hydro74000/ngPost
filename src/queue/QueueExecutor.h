// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What the scheduler asks of a runtime, and the acknowledgements it waits
// for (plan_queue.md §3.4). Every acknowledgement carries (post id, run id)
// so one from a replaced run or artifact set can be rejected. A slot stays
// taken until its runtime acknowledged quiescence or the end of its work.
//
// Implemented by the PostingJob adapter (lot C3) and FakeQueueExecutor.
//
//========================================================================

#ifndef QUEUE_QUEUEEXECUTOR_H
#define QUEUE_QUEUEEXECUTOR_H

#include "queue/QueueStore.h"
#include "queue/QueueTypes.h"

#include <QObject>
#include <QString>

namespace queue
{

class QueueExecutor : public QObject
{
    Q_OBJECT

public:
    using QObject::QObject;
    ~QueueExecutor() override = default;

    //! Runs one preparation step of artifact set @p setId.
    virtual void prepareStep(qint64 postId,
                             const QString &runId,
                             const QString &setId,
                             PrepStep step) = 0;
    //! Starts the transfer of a ready entry (its verified set, if any).
    virtual void activate(qint64 postId, const QString &runId, const QString &setId) = 0;
    virtual void pauseTransfer(qint64 postId) = 0;
    virtual void resumeTransfer(qint64 postId) = 0;
    //! Asks the runtime of @p postId to stop. Keep and Abandon end with
    //! quiesced(); Stop goes through transferFinished() and finalized().
    virtual void interrupt(qint64 postId, const QString &runId, Disposition disposition) = 0;
    //! F2, once the result of the run is durable (F1): publishes its NZB, ends
    //! with finalized(ok).
    virtual void finalize(qint64 postId, const QString &runId) = 0;
    //! After F3: the local work of the post (post info file, commands, upload,
    //! cleanup), then the runtime goes.
    virtual void completeLocalWork(qint64 postId, const QString &runId) = 0;
    //! A blocked finalization: F2 tried again, ending with finalized(), or the
    //! planning abandoned (recorded by the scheduler; the runtime just goes).
    virtual void retryFinalization(qint64 postId, const QString &runId) = 0;
    virtual void abandonPlanning(qint64 postId, const QString &runId) = 0;
    //! The runtime of @p postId still holds something only it can settle
    //! (renamed sources): its entry must stay, even after a failure.
    virtual bool holdsUnsettledWork(qint64 postId) const
    {
        Q_UNUSED(postId)
        return false;
    }
    //! The transfer of @p runId has engaged its manifest: stopped now, it
    //! stays resumable. Read as it is, before transferStarted() is delivered.
    virtual bool transferManifestEngaged(qint64 postId, const QString &runId) const
    {
        Q_UNUSED(postId)
        Q_UNUSED(runId)
        return false;
    }

signals:
    void stepFinished(qint64 postId,
                      const QString &runId,
                      const QString &setId,
                      queue::PrepStep step,
                      bool ok,
                      const QString &error,
                      qint64 bytes);
    void transferStarted(qint64 postId, const QString &runId);
    //! The transfer is over, producers stopped and joined, history flushed:
    //! what F1 records.
    void transferFinished(qint64 postId, const QString &runId, const queue::AttemptResult &result);
    //! What a runtime confirmed could not be written to the history: its
    //! outcome waits, kept, until it can be (lot C6.5).
    void historyRefused(qint64 postId, const QString &runId, const QString &error);
    void finalized(qint64 postId, const QString &runId, bool ok, const QString &error);
    //! What followed F3 was handed over: when @p postActionsQueued, the post
    //! commands runner reports its end (PostCmdRunner::taskFinished).
    void localWorkQueued(qint64 postId, const QString &runId, bool postActionsQueued);
    //! Barriers passed: tools stopped, connections closed, article events flushed.
    //! @p activeMs: transfer time of the run kept, recorded with its interruption.
    void quiesced(qint64 postId,
                  const QString &runId,
                  bool ok,
                  bool manifestEngaged,
                  qint64 activeMs = 0);
    //! Live progress, for views only; never used for a decision.
    //! @p remainingBytes: what is left to send, about (lot C7b.7).
    void progress(qint64 postId, int percent, qint64 bytesPerSecond, qint64 remainingBytes);
    void stepProgress(qint64 postId, queue::PrepStep step, int percent);
};

} // namespace queue

#endif // QUEUE_QUEUEEXECUTOR_H
