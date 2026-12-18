// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// See PostingJobExecutor.h.
//
//========================================================================

#include "PostingJobExecutor.h"

#include "PostingJob.h"
#include "queue/PostQueue.h"

#include <QTimer>

using namespace queue;

PostingJobExecutor::PostingJobExecutor(const PostQueue *queue,
                                       Factory factory,
                                       QString ownerId,
                                       QObject *parent)
    : QueueExecutor(parent)
    , _queue(queue)
    , _factory(std::move(factory))
    , _ownerId(std::move(ownerId))
{
    // What a preparation made is durable (lot C5.8): nothing is kept here.
    _progressTimer = new QTimer(this);
    _progressTimer->setObjectName(QStringLiteral("progressTimer")); // tests watch it stop
    _progressTimer->setInterval(500);
    connect(_progressTimer, &QTimer::timeout, this, &PostingJobExecutor::reportProgress);
}

void PostingJobExecutor::reportProgress()
{
    bool active = false;
    for (auto it = _runtimes.cbegin(); it != _runtimes.cend(); ++it) {
        const PostingJob *job = it->job;
        if (!job)
            continue;
        // A preparation: what its tool says, once it has said a percentage
        // (user test 2026-12-04: the queue showed 0 % throughout).
        if (it->phase == Phase::Preparing) {
            if (!it->stepRunning)
                continue; // prepared, waiting: nothing runs
            active = true;
            if (job->toolPercent() >= 0)
                emit stepProgress(it.key(), it->step, job->toolPercent());
            continue;
        }
        if (it->phase != Phase::Transferring)
            continue;
        active = true;
        // Over the whole post: a resume does not start again from 0 %.
        const uint total = job->nbArticlesOfPost();
        const int percent = total == 0
            ? 0
            : static_cast<int>(qMin<quint64>(100, quint64(job->nbArticlesDone()) * 100 / total));
        // Left: the articles not done, whole; the same bytes as its rate.
        const qint64 left = static_cast<qint64>(total - qMin(total, job->nbArticlesDone()))
            * job->articleSizeBytes();
        emit progress(it.key(), percent, job->bytesPerSecond(), left);
    }
    if (!active)
        _progressTimer->stop();
}

PostingJobExecutor::~PostingJobExecutor()
{
    // Torn down with work still running (an exit whose close could not be
    // written): a transfer stops the way a Keep does, producers joined and
    // confirmed articles flushed, before its job is deleted. No result is
    // recorded: the run is found unfinished at the next start. The job's own
    // destructor stops a tool that still runs.
    for (const Runtime &runtime : std::as_const(_runtimes)) {
        PostingJob *job = runtime.job;
        if (!job)
            continue;
        disconnect(job, nullptr, this, nullptr);
        if (runtime.phase != Phase::Preparing)
            job->finishTransfer();
        delete job;
    }
}

PostingJob *PostingJobExecutor::runtime(qint64 postId) const
{
    return _runtimes.value(postId).job;
}

bool PostingJobExecutor::transferManifestEngaged(qint64 postId, const QString &runId) const
{
    // Engaged by the job itself, before its postingStarted() reaches anyone
    // (review 164.1).
    const auto it = _runtimes.constFind(postId);
    return it != _runtimes.cend() && it->runId == runId && it->job
        && it->job->transferManifestEngaged();
}


void PostingJobExecutor::later(std::function<void()> emitter)
{
    QMetaObject::invokeMethod(this, std::move(emitter), Qt::QueuedConnection);
}

PostingJob *PostingJobExecutor::createJob(qint64 postId, const QString &runId, const QString &setId)
{
    const QueueEntry *entry = _queue->find(postId);
    if (!entry || !_factory)
        return nullptr;
    JobExecutionContext context;
    context.ownerId = _ownerId;
    context.postId = postId;
    context.runId = runId;
    context.origin = entry->origin;
    context.tabNumber = entry->tabNumber;
    context.setId = setId;
    if (!setId.isEmpty() && entry->artifacts.id == setId) {
        context.setCurrent = true;
        context.setRoot = entry->artifacts.root;
        context.setGeneration = entry->artifacts.generation;
        context.setRecipeRevision = entry->artifacts.recipeRevision;
    }
    PostingJob *job = _factory(*entry, context);
    if (job && !job->parent())
        job->setParent(this);
    return job;
}

bool PostingJobExecutor::isCurrent(qint64 postId,
                                   const PostingJob *job,
                                   const QString &runId,
                                   Phase phase) const
{
    const auto it = _runtimes.constFind(postId);
    return it != _runtimes.cend() && it->job == job && it->runId == runId && it->phase == phase;
}

void PostingJobExecutor::releaseRuntime(qint64 postId)
{
    const auto it = _runtimes.find(postId);
    if (it == _runtimes.end())
        return;
    if (PostingJob *job = it->job) {
        disconnect(job, nullptr, this, nullptr);
        job->deleteLater();
    }
    _runtimes.erase(it);
}

// --- preparation -----------------------------------------------------------------

void PostingJobExecutor::prepareStep(qint64 postId,
                                     const QString &runId,
                                     const QString &setId,
                                     PrepStep step)
{
    PostingJob *job = nullptr;
    const auto it = _runtimes.constFind(postId);
    if (it != _runtimes.cend()) {
        if (it->runId != runId || it->setId != setId || it->phase != Phase::Preparing) {
            // Another run still holds a runtime: never two jobs for one post.
            later([this, postId, runId, setId, step] {
                emit stepFinished(postId, runId, setId, step, false, QStringLiteral("busy"), 0);
            });
            return;
        }
        job = it->job;
    }
    if (!job) {
        job = createJob(postId, runId, setId);
        if (!job) {
            later([this, postId, runId, setId, step] {
                emit stepFinished(postId,
                                  runId,
                                  setId,
                                  step,
                                  false,
                                  QStringLiteral("no_runtime"),
                                  0);
            });
            return;
        }
        connect(job,
                &PostingJob::preparationStepFinished,
                this,
                [this, postId, job, runId, setId](PrepStep done,
                                                  bool ok,
                                                  const QString &error,
                                                  qint64 bytes) {
            onStepEnded(postId, job, runId, setId, done, ok, error, bytes);
        });
        Runtime runtime;
        runtime.job = job;
        runtime.runId = runId;
        runtime.setId = setId;
        _runtimes.insert(postId, runtime);
    }
    Runtime &runtime = _runtimes[postId];
    runtime.stepRunning = true; // before: a step may end at once
    runtime.step = step;
    emit stepProgress(postId, step, 0); // its view starts from nothing, under its own name
    _progressTimer->start();            // its tool's progress, every 500 ms
    job->runPreparationStep(step);      // a step that cannot start reports it too
}

void PostingJobExecutor::onStepEnded(qint64 postId,
                                     PostingJob *job,
                                     const QString &runId,
                                     const QString &setId,
                                     PrepStep step,
                                     bool ok,
                                     const QString &error,
                                     qint64 bytes)
{
    if (!isCurrent(postId, job, runId, Phase::Preparing) || _runtimes[postId].setId != setId)
        return; // a replaced runtime, or one being stopped
    _runtimes[postId].stepRunning = false;
    // Nothing else runs now. A job still holding renamed sources keeps the
    // only map back to their names: it stays until they are restored. One
    // whose tool ended unproven stays with its slot: the tool may still write.
    const bool over = !ok || step == PrepStep::Collect;
    if (over && !job->hasUnrestoredSources() && !job->holdsUnprovenTool())
        releaseRuntime(postId);
    emit stepFinished(postId, runId, setId, step, ok, error, bytes);
}

// --- transfer -------------------------------------------------------------------

void PostingJobExecutor::activate(qint64 postId, const QString &runId, const QString &setId)
{
    PostingJob *job = nullptr;
    const auto it = _runtimes.constFind(postId);
    if (it != _runtimes.cend()) {
        if (it->runId != runId || it->setId != setId || it->phase != Phase::Preparing) {
            later([this, postId, runId] {
                emit transferFinished(postId, runId, notSent(QStringLiteral("failed")));
            });
            return;
        }
        job = it->job; // kept by its preparation
    } else {
        job = createJob(postId, runId, setId);
        if (!job) {
            later([this, postId, runId] {
                emit transferFinished(postId, runId, notSent(QStringLiteral("failed")));
            });
            return;
        }
        Runtime runtime;
        runtime.job = job;
        runtime.runId = runId;
        runtime.setId = setId;
        _runtimes.insert(postId, runtime);
    }
    _runtimes[postId].phase = Phase::Transferring;
    _progressTimer->start();
    connect(job, &PostingJob::postingStarted, this, [this, postId, job, runId] {
        if (isCurrent(postId, job, runId, Phase::Transferring))
            emit transferStarted(postId, runId);
    }, Qt::QueuedConnection);
    // PostingJob may end through both signals: the run ends once.
    for (auto ended : { &PostingJob::postingFinished, &PostingJob::noMoreConnection })
        connect(job, ended, this, [this, postId, job, runId] {
            onTransferEnded(postId, job, runId);
        }, Qt::QueuedConnection);
    emit runtimeActivated(postId, job);
    // Bound now, started on the next turn of the event loop, as the historical
    // queue did: a stop asked in between ends it before any byte is sent. A
    // Keep in between took the runtime away: then it never starts at all.
    QMetaObject::invokeMethod(this, [this, postId, runId, job = QPointer<PostingJob>(job)] {
        if (!job || !isCurrent(postId, job, runId, Phase::Transferring))
            return;
        // Its manifest is read from the history (lot C5.8): unreadable, nothing
        // starts, no result is recorded, the post waits for a new attempt.
        if (!job->activateTransfer(PreparedManifest()) && job->activationStoreFailed()) {
            emit runtimeKept(postId, job); // its views and VPN let go of it first
            releaseRuntime(postId);
            AttemptResult attempt = notSent(QStringLiteral("failed"));
            attempt.storeFailed = true;
            emit transferFinished(postId, runId, attempt);
        }
    }, Qt::QueuedConnection);
}

AttemptResult PostingJobExecutor::notSent(const QString &result)
{
    AttemptResult attempt;
    attempt.result = result;
    attempt.endCause = result == QLatin1String("cancelled") ? QStringLiteral("user_stop")
                                                            : QStringLiteral("technical");
    attempt.transferred = false;
    return attempt;
}

namespace
{
//! How often confirmations the history refused are flushed again (lot C6.5).
constexpr int kFlushRetryMs = 1000;
} // namespace

void PostingJobExecutor::onTransferEnded(qint64 postId, PostingJob *job, const QString &runId)
{
    if (!isCurrent(postId, job, runId, Phase::Transferring))
        return;
    Runtime &runtime = _runtimes[postId];
    if (runtime.ended)
        return;
    runtime.ended = true;
    const PostingJob::TransferOutcome outcome = job->finishTransfer();
    if (!outcome.flushed) {
        // What it confirmed is not all in the history: nothing is reported, its
        // run and its own end stay, until the history holds them (lot C6.5).
        runtime.phase = Phase::Flushing;
        runtime.keepAfterFlush = false;
        runtime.pending = outcome;
        emit historyRefused(postId, runId, QStringLiteral("history_flush_failed"));
        retryFlush(postId, runId);
        return;
    }
    endTransfer(postId, job, runId, outcome);
}

void PostingJobExecutor::endTransfer(qint64 postId,
                                     PostingJob *job,
                                     const QString &runId,
                                     const PostingJob::TransferOutcome &outcome)
{
    Runtime &runtime = _runtimes[postId];
    // The runtime stays for F2 and for what follows F3: only the transfer ends.
    runtime.phase = Phase::Finalizing;
    const bool keepAsked = runtime.keepAskedWhileFlushing;
    runtime.keepAskedWhileFlushing = false;
    AttemptResult attempt;
    attempt.result = outcome.result;
    attempt.endCause = outcome.endCause;
    attempt.avgSpeed = outcome.avgSpeed;
    attempt.activeMs = outcome.activeMs;
    attempt.transferred = outcome.transferred;
    emit transferEnded(postId, job);
    emit transferFinished(postId, runId, attempt);
    if (keepAsked) {
        const bool manifest = job->transferManifestEngaged();
        later([this, postId, runId, manifest] { emit quiesced(postId, runId, true, manifest); });
    }
}

void PostingJobExecutor::retryFlush(qint64 postId, const QString &runId)
{
    const QPointer<PostingJob> job = _runtimes.value(postId).job;
    QTimer::singleShot(kFlushRetryMs, this, [this, postId, runId, job] {
        if (!job || !isCurrent(postId, job, runId, Phase::Flushing))
            return;
        // Never waited for: the history's worker tries, the interface goes on.
        job->flushHistoryLater([this, postId, runId, job](bool flushed) {
            if (!job || !isCurrent(postId, job, runId, Phase::Flushing))
                return;
            if (!flushed) {
                emit historyRefused(postId, runId, QStringLiteral("history_flush_failed"));
                retryFlush(postId, runId);
                return;
            }
            // Its outcome as decided when it ended, its time and speed then.
            const Runtime &runtime = _runtimes.value(postId);
            PostingJob::TransferOutcome outcome = runtime.pending;
            outcome.flushed = true;
            if (runtime.keepAfterFlush)
                completeKeep(postId, job, runId, outcome);
            else
                endTransfer(postId, job, runId, outcome);
        });
    });
}

void PostingJobExecutor::finalize(qint64 postId, const QString &runId)
{
    const auto it = _runtimes.constFind(postId);
    if (it == _runtimes.cend()) {
        // Its transfer's runtime is gone (an earlier session): F2 is repaired
        // from the history, never acknowledged with nothing done (lot C6.5).
        repairFinalization(postId, runId);
        return;
    }
    if (it->runId != runId || it->phase != Phase::Finalizing || !it->job) {
        // Another run's runtime, or one not finalizing: nothing published,
        // and said, so the queue never waits for an answer that never comes.
        later([this, postId, runId] {
            emit finalized(postId, runId, false, QStringLiteral("runtime_busy"));
        });
        return;
    }
    QString error;
    const bool published = it->job->publishDeliverable(&error);
    later([this, postId, runId, published, error] {
        emit finalized(postId, runId, published, error);
    });
}

void PostingJobExecutor::completeLocalWork(qint64 postId, const QString &runId)
{
    const auto it = _runtimes.constFind(postId);
    if (it == _runtimes.cend() || it->runId != runId || !it->job) {
        emit localWorkQueued(postId, runId, false);
        return;
    }
    PostingJob *job = it->job;
    if (job->isFinalizationRepair()) {
        // Its archives are the recovery's, which knows their tools' proofs
        // (lot C6.3); its sheet only if its F2 published (lot C6.5).
        job->runPostFinalizationWork(job->repairPublished());
    } else {
        // Only archives whose tool is proven stopped may go (an "exited" one is not).
        job->allowArtifactCleanup(job->hasPostFinishedSuccessfully()
                                  && job->preparedSetStopProven());
        if (!job->preparedSetStopProven())
            job->noticeArtifactsKept(); // nothing proves them unused (lot C5.12)
        // F2 published something only if articles were sent: no sheet, script or
        // upload for a post that produced no NZB.
        job->runPostFinalizationWork(job->hasTransferStarted());
    }
    const bool queued = job->postActionsQueued();
    emit runtimeEnded(postId, job);
    // Its sources not settled, the runtime stays: it holds the way back, and
    // the journal its moves (lot C5.7).
    if (job->settleSources())
        releaseRuntime(postId);
    emit localWorkQueued(postId, runId, queued);
}

void PostingJobExecutor::pauseTransfer(qint64 postId)
{
    const Runtime runtime = _runtimes.value(postId);
    if (runtime.job && runtime.phase == Phase::Transferring)
        runtime.job->pause();
}

void PostingJobExecutor::resumeTransfer(qint64 postId)
{
    const Runtime runtime = _runtimes.value(postId);
    if (runtime.job && runtime.phase == Phase::Transferring)
        runtime.job->resume();
}

// --- stops ----------------------------------------------------------------------

void PostingJobExecutor::interrupt(qint64 postId, const QString &runId, Disposition disposition)
{
    const auto it = _runtimes.find(postId);
    if (it == _runtimes.end() || it->runId != runId) {
        // Nothing runs for this run: the stop holds at once.
        if (disposition == Disposition::Stop)
            later([this, postId, runId] {
                emit transferFinished(postId, runId, notSent(QStringLiteral("cancelled")));
            });
        else
            later([this, postId, runId] { emit quiesced(postId, runId, true, false); });
        return;
    }
    if (it->phase == Phase::Transferring) {
        if (disposition == Disposition::Stop && it->job) {
            emit it->job->stopPosting(); // terminal: ends through onTransferEnded()
            return;
        }
        keepTransfer(postId, runId);
        return;
    }
    if (it->phase == Phase::Flushing) {
        // Its outcome is already decided, waiting for the history: a keep asked
        // after its own end is answered after that end, nothing else changes it.
        if (!it->keepAfterFlush && disposition != Disposition::Stop)
            it->keepAskedWhileFlushing = true;
        return;
    }
    if (it->phase == Phase::Finalizing) {
        // Its transfer already ended on its own: its result, on its way,
        // answers a stop; a kept interruption is answered after it, so that
        // the first durable outcome wins (lot C6.5). Its runtime stays for F2.
        if (disposition != Disposition::Stop) {
            const bool manifest = it->job && it->job->transferManifestEngaged();
            later(
                [this, postId, runId, manifest] { emit quiesced(postId, runId, true, manifest); });
        }
        return;
    }
    quiescePreparation(postId, runId);
}

//! A preparation stops asynchronously: its tool's supervisor answers. Asked
//! again while it stops, the same answer comes; a later ask is answered again.
void PostingJobExecutor::quiescePreparation(qint64 postId, const QString &runId)
{
    Runtime &runtime = _runtimes[postId];
    PostingJob *job = runtime.job;
    if (!job) {
        later([this, postId, runId] { emit quiesced(postId, runId, false, false); });
        return;
    }
    if (runtime.phase == Phase::Quiescing && runtime.quiesceAsked)
        return; // under way: its answer covers this ask too
    runtime.phase = Phase::Quiescing;
    runtime.quiesceAsked = true;
    // Connected before the ask: the answer may come at once.
    connect(job, &PostingJob::preparationQuiesced, this, [this, postId, job, runId](bool proven) {
        if (!isCurrent(postId, job, runId, Phase::Quiescing))
            return; // a replaced runtime
        _runtimes[postId].quiesceAsked = false;
        if (proven)
            releaseRuntime(postId);
        // otherwise the runtime and its slot stay: the stop is not proven
        emit quiesced(postId, runId, proven, false);
    }, Qt::SingleShotConnection);
    job->quiescePreparation();
}

//! An interruption kept (Hold, "post now", close and keep): producers stopped
//! and joined, the history flushed, no result recorded. Its successor resumes
//! the transfer manifest; in-flight articles were classified by their closing.
void PostingJobExecutor::keepTransfer(qint64 postId, const QString &runId)
{
    Runtime &runtime = _runtimes[postId];
    PostingJob *job = runtime.job;
    if (!job) {
        later([this, postId, runId] { emit quiesced(postId, runId, false, false); });
        return;
    }
    runtime.phase = Phase::Quiescing;
    const PostingJob::TransferOutcome outcome = job->finishTransfer();
    if (!outcome.flushed) {
        // What it confirmed is not all in the history: kept only once it is,
        // the runtime staying meanwhile (lot C6.5).
        runtime.phase = Phase::Flushing;
        runtime.keepAfterFlush = true;
        runtime.pending = outcome;
        emit historyRefused(postId, runId, QStringLiteral("history_flush_failed"));
        retryFlush(postId, runId);
        return;
    }
    completeKeep(postId, job, runId, outcome);
}

void PostingJobExecutor::completeKeep(qint64 postId,
                                      PostingJob *job,
                                      const QString &runId,
                                      const PostingJob::TransferOutcome &outcome)
{
    _runtimes[postId].phase = Phase::Quiescing;
    const bool manifest = job->transferManifestEngaged();
    emit runtimeKept(postId, job);
    // A source whose move is not settled keeps its runtime, and the stop is
    // not proven: no new run while the journal says it is aside (lot C5.7).
    const bool settled = job->settleSources();
    if (settled)
        releaseRuntime(postId); // its archives stay: no cleanup was allowed
    const qint64 activeMs = outcome.activeMs;
    later([this, postId, runId, settled, manifest, activeMs] {
        emit quiesced(postId, runId, settled, manifest, activeMs);
    });
}

void PostingJobExecutor::retryFinalization(qint64 postId, const QString &runId)
{
    finalize(postId, runId);
}

void PostingJobExecutor::repairFinalization(qint64 postId, const QString &runId)
{
    const queue::QueueEntry *entry = _queue->find(postId);
    if (!entry || entry->runId != runId) {
        // Moot: answered all the same, never waited for in vain.
        later([this, postId, runId] {
            emit finalized(postId, runId, false, QStringLiteral("no_entry"));
        });
        return;
    }
    JobExecutionContext context;
    context.ownerId = _ownerId;
    context.postId = postId;
    context.runId = runId;
    context.origin = entry->origin;
    context.tabNumber = entry->tabNumber;
    QString error;
    PostingJob *job = _repairFactory ? _repairFactory(*entry, context, &error) : nullptr;
    if (!job) {
        if (error.isEmpty())
            error = QStringLiteral("no_runtime");
        later([this, postId, runId, error] { emit finalized(postId, runId, false, error); });
        return;
    }
    if (!job->parent())
        job->setParent(this);
    Runtime runtime;
    runtime.job = job;
    runtime.runId = runId;
    runtime.phase = Phase::Finalizing;
    runtime.ended = true; // no transfer to report
    _runtimes.insert(postId, runtime);
    const bool published = job->publishDeliverable(&error);
    later([this, postId, runId, published, error] {
        emit finalized(postId, runId, published, error);
    });
}

void PostingJobExecutor::abandonPlanning(qint64 postId, const QString &runId)
{
    const auto it = _runtimes.constFind(postId);
    if (it != _runtimes.cend() && it->runId == runId && it->job) {
        // No deliverable, no post action, archives kept for a resume. Never
        // reached with a source aside (Collect refuses), checked all the same.
        emit runtimeEnded(postId, it->job);
        if (it->job->settleSources())
            releaseRuntime(postId);
    }
    emit localWorkQueued(postId, runId, false);
}
