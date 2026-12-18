// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The QueueExecutor that drives real PostingJobs (plan_queue.md §3.4, lot C3).
//
// A runtime exists only while it works: from the first preparation step to
// Collect, then again from the activation to the end of the transfer. What a
// preparation produced is kept as a PreparedManifest in between, so an entry
// waiting in Prepared holds no job. Every signal of a job is checked against
// the (post, run, artifact set, phase, job instance) it was issued for, and a
// run ends once even though PostingJob may say it twice.
//
// The end of a run follows plan_queue.md §6.2: transferFinished() carries what
// F1 records, finalize() publishes the NZB (F2), completeLocalWork() runs what
// follows F3, then the runtime goes. Keeping a running transfer stops it
// without a result: its post stays queued, resumed by the next runtime.
//
//========================================================================

#ifndef POSTINGJOBEXECUTOR_H
#define POSTINGJOBEXECUTOR_H

#include "PostingJob.h"
#include "PostingJobExecution.h"
#include "queue/QueueEntry.h"
#include "queue/QueueExecutor.h"

#include <QHash>
#include <QPointer>

class QTimer;

#include <functional>

class PostingJob;

namespace queue
{
class PostQueue;
}

class PostingJobExecutor : public queue::QueueExecutor
{
    Q_OBJECT

public:
    //! Builds the job of an entry: frozen options, secret, no new draw.
    using Factory =
        std::function<PostingJob *(const queue::QueueEntry &, const JobExecutionContext &)>;

    PostingJobExecutor(const queue::PostQueue *queue,
                       Factory factory,
                       QString ownerId = {},
                       QObject *parent = nullptr);
    ~PostingJobExecutor() override;

    //! Builds the runtime that finishes the finalization of an entry whose
    //! transfer's runtime is gone (lot C6.5); null, with why, when it cannot.
    using RepairFactory = std::function<
        PostingJob *(const queue::QueueEntry &, const JobExecutionContext &, QString *error)>;
    void setRepairFactory(RepairFactory factory) { _repairFactory = std::move(factory); }

    void prepareStep(qint64 postId,
                     const QString &runId,
                     const QString &setId,
                     queue::PrepStep step) override;
    void activate(qint64 postId, const QString &runId, const QString &setId) override;
    void pauseTransfer(qint64 postId) override;
    void resumeTransfer(qint64 postId) override;
    void interrupt(qint64 postId, const QString &runId, queue::Disposition disposition) override;
    void finalize(qint64 postId, const QString &runId) override;
    void completeLocalWork(qint64 postId, const QString &runId) override;
    void retryFinalization(qint64 postId, const QString &runId) override;
    void abandonPlanning(qint64 postId, const QString &runId) override;
    //! A failed preparation keeps its runtime only while sources are renamed.
    bool holdsUnsettledWork(qint64 postId) const override { return _runtimes.contains(postId); }
    bool transferManifestEngaged(qint64 postId, const QString &runId) const override;

    //! The live job of @p postId, or null.
    PostingJob *runtime(qint64 postId) const;

signals:
    //! A runtime is about to transfer, before its first byte: views connect here.
    void runtimeActivated(qint64 postId, PostingJob *job);
    //! The transfer of @p job is over (producers stopped); the job stays for
    //! its finalization.
    void transferEnded(qint64 postId, PostingJob *job);
    //! @p job goes, after its local work or an abandon; alive during this
    //! signal only.
    void runtimeEnded(qint64 postId, PostingJob *job);
    //! The transfer of @p job was kept for a restart: its post stays queued
    //! under a new run. Alive during this signal only.
    void runtimeKept(qint64 postId, PostingJob *job);

private:
    enum class Phase {
        Preparing,
        Transferring,
        Flushing,   //!< transfer over, its confirmations not all in the history yet
        Finalizing, //!< transfer over: F2, then the work after F3
        Quiescing
    };
    struct Runtime
    {
        QPointer<PostingJob> job;
        QString runId;
        QString setId;
        Phase phase = Phase::Preparing;
        bool ended = false;        //!< the transfer end was already reported
        bool stepRunning = false;  //!< a preparation step runs: its tool's progress is told
        queue::PrepStep step = queue::PrepStep::Compress; //!< the step it runs or last ran
        bool quiesceAsked = false; //!< its preparation's stop awaits its answer
        //! Flushing: what follows once the history holds its confirmations, a
        //! kept interruption or the transfer's own end (lot C6.5)...
        bool keepAfterFlush = false;
        //! ...and a keep asked meanwhile, answered after that end.
        bool keepAskedWhileFlushing = false;
        //! Flushing: its outcome as it was decided, kept until it is reported.
        PostingJob::TransferOutcome pending;
    };

    //! A finalization repaired without its transfer's runtime (lot C6.5).
    void repairFinalization(qint64 postId, const QString &runId);
    PostingJob *createJob(qint64 postId, const QString &runId, const QString &setId);
    bool isCurrent(qint64 postId, const PostingJob *job, const QString &runId, Phase phase) const;
    void releaseRuntime(qint64 postId);
    void quiescePreparation(qint64 postId, const QString &runId);
    //! Its transfer over and its confirmations in the history: reported.
    void endTransfer(qint64 postId,
                     PostingJob *job,
                     const QString &runId,
                     const PostingJob::TransferOutcome &outcome);
    //! Its interruption kept, its confirmations in the history: let go.
    void completeKeep(qint64 postId,
                      PostingJob *job,
                      const QString &runId,
                      const PostingJob::TransferOutcome &outcome);
    //! Its confirmations flushed again later, until the history holds them.
    void retryFlush(qint64 postId, const QString &runId);
    void onStepEnded(qint64 postId,
                     PostingJob *job,
                     const QString &runId,
                     const QString &setId,
                     queue::PrepStep step,
                     bool ok,
                     const QString &error,
                     qint64 bytes);
    void onTransferEnded(qint64 postId, PostingJob *job, const QString &runId);
    void keepTransfer(qint64 postId, const QString &runId);
    static queue::AttemptResult notSent(const QString &result);
    //! Acknowledgements leave on the event loop: never inside the command.
    void later(std::function<void()> emitter);

    const queue::PostQueue *_queue;
    Factory _factory;
    RepairFactory _repairFactory;
    QString _ownerId;
    QHash<qint64, Runtime> _runtimes;
    //! While a transfer runs, its progress is told to views (lot C7a).
    QTimer *_progressTimer = nullptr;
    void reportProgress();
};

#endif // POSTINGJOBEXECUTOR_H
