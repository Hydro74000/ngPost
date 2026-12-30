// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// See QueueScheduler.h. Handlers of acknowledgements only record facts in the
// queue and schedule a re-evaluation; commands to the runtimes are issued from
// reevaluate() alone, so an acknowledgement emitted synchronously can never
// re-enter a decision half-made.
//
//========================================================================

#include "QueueScheduler.h"

#include <QTimer>
#include <QUuid>

#include <optional>
#include <utility>

namespace queue
{

QueueScheduler::QueueScheduler(PostQueue *queue,
                               QueueExecutor *executor,
                               Budget budget,
                               QObject *parent)
    : QObject(parent)
    , _queue(queue)
    , _executor(executor)
    , _budget(std::move(budget))
{
    // Space comes back without any event of the queue: looked at again.
    _spaceRecheck = new QTimer(this);
    _spaceRecheck->setSingleShot(true);
    _spaceRecheck->setInterval(_budget.recheckMs);
    connect(_spaceRecheck, &QTimer::timeout, this, &QueueScheduler::scheduleReevaluate);
    connect(_queue, &PostQueue::changed, this, &QueueScheduler::scheduleReevaluate);
    connect(_queue,
            &PostQueue::runtimeActionRequested,
            this,
            &QueueScheduler::onRuntimeActionRequested);
    connect(_queue, &PostQueue::pausedChanged, this, &QueueScheduler::onPausedChanged);
    connect(_executor, &QueueExecutor::stepFinished, this, &QueueScheduler::onStepFinished);
    connect(_executor, &QueueExecutor::transferStarted, this, [this](qint64, const QString &runId) {
        _startedRuns.insert(runId);
        scheduleReevaluate(); // what comes next may now be prepared
    });
    connect(_executor, &QueueExecutor::transferFinished, this, &QueueScheduler::onTransferFinished);
    connect(_executor, &QueueExecutor::finalized, this, &QueueScheduler::onFinalized);
    // Its outcome waits for the history: the queue waits too, and a close
    // says it could not save it (lot C6.5).
    connect(_executor,
            &QueueExecutor::historyRefused,
            this,
            [this](qint64 postId, const QString &runId, const QString &) {
        if (!isCurrent(postId, runId))
            return;
        _awaitingHistory.insert(postId);
        enterTechnicalPause(QLatin1String(kHistoryFlushPending));
    });
    connect(_executor, &QueueExecutor::quiesced, this, &QueueScheduler::onQuiesced);
    // A local finalization lasts until its local work is handed over.
    connect(_executor,
            &QueueExecutor::localWorkQueued,
            this,
            [this](qint64 postId, const QString &runId, bool) {
        if (_localFinalization == postId && _localFinalizationRun == runId) {
            endLocalFinalization();
            scheduleReevaluate();
        }
    });
}

void QueueScheduler::setRoom(int preparedMax, qint64 marginBytes)
{
    _budget.preparedMax = preparedMax;
    _budget.marginBytes = marginBytes;
    scheduleReevaluate();
}

void QueueScheduler::setAdmission(std::function<Admission(const QueueEntry &)> admission)
{
    _admission = std::move(admission);
}

void QueueScheduler::setSwitchPreflight(
    std::function<Admission(const QueueEntry &, const QueueEntry &)> preflight)
{
    _preflight = std::move(preflight);
}

void QueueScheduler::scheduleReevaluate()
{
    if (_scheduled)
        return;
    _scheduled = true;
    QMetaObject::invokeMethod(this, &QueueScheduler::reevaluate, Qt::QueuedConnection);
}

void QueueScheduler::reevaluate()
{
    _scheduled = false;
    _spaceShort = false;
    if (_technicalPause)
        return; // only the last durable state is known: nothing starts
    handleIntent();
    if (_technicalPause)
        return;
    // A transfer's F2 the history refused, asked again once it goes on.
    finalizeAgain();
    if (_queue->isPaused() || _closing || _technicalPause)
        return; // a running step finishes; nothing new starts, not even a preparation
    // An F2 answered first, whichever asked it: a history that refused it
    // pauses the queue before anything else starts (lot C6.5).
    if (!_awaitingF2.isEmpty())
        return;
    // Nothing left to send: finalized locally, never activated (lot C6.5).
    if (!finalizeWhatHasNothingLeft())
        return;
    startLocalFinalization();
    if (!_awaitingF2.isEmpty())
        return;
    // Room come back: what waited for it goes on, in its place (lot C6.8).
    if (!liftResourceBlocks())
        return;
    // The head first: anticipation never delays a transfer that can start.
    activateHead();
    // A write just failed, or the admission's handlers closed or paused the
    // queue: not one more decision.
    if (_technicalPause || _closing || _queue->isPaused())
        return;
    if (const QueueEntry *prep = _queue->entryInSlot(Slot::Preparation))
        continuePreparation(*prep);
    else
        startPreparation();
    if (!_technicalPause)
        activateHead(); // a preparation that could not start may leave the head ready
    recheckSpaceLater();
}

bool QueueScheduler::isCurrent(qint64 postId, const QString &runId) const
{
    const QueueEntry *entry = _queue->find(postId);
    return entry && entry->runId == runId;
}

void QueueScheduler::startLocalFinalization()
{
    if (_localFinalization != 0)
        return;
    for (const QueueEntry &entry : _queue->snapshot(Domain::Session)) {
        // A held entry restored Finalizing waits for the user (lot C6.6b).
        if (entry.lifecycle != Lifecycle::Finalizing || entry.slot != Slot::None
            || entry.blocked.isBlocked() || entry.held || _pendingStops.contains(entry.postId))
            continue;
        // No transfer slot: it sends nothing, and may go on beside a transfer.
        _localFinalization = entry.postId;
        _localFinalizationRun = entry.runId;
        _awaitingF2.insert(entry.postId);
        _executor->finalize(entry.postId, entry.runId);
        return;
    }
}

bool QueueScheduler::abandonWaitingFinalizations()
{
    for (const QueueEntry &entry : _queue->snapshot(Domain::Session)) {
        if (entry.lifecycle != Lifecycle::Finalizing || entry.slot != Slot::None
            || entry.postId == _localFinalization || _awaitingF2.contains(entry.postId))
            continue;
        if (!_queue->engineFinishFinalization(entry.postId,
                                              entry.runId,
                                              FinalizationStep::Kind::Abandon)) {
            enterTechnicalPause(QStringLiteral("store_failed"));
            return false;
        }
        _executor->abandonPlanning(entry.postId, entry.runId);
    }
    return true;
}

NothingLeft QueueScheduler::askNothingLeft(const QueueEntry &entry)
{
    // Only "something left" is remembered, for that run and revision (C6.5d).
    const QString checked = entry.runId + QLatin1Char('/') + QString::number(entry.recipeRevision);
    if (_somethingLeft.value(entry.postId) == checked)
        return NothingLeft::SomethingLeft;
    const NothingLeft answer = _nothingLeft(entry);
    if (answer == NothingLeft::SomethingLeft)
        _somethingLeft.insert(entry.postId, checked);
    else
        _somethingLeft.remove(entry.postId);
    return answer;
}

bool QueueScheduler::finalizeWhatHasNothingLeft()
{
    if (!_nothingLeft)
        return true;
    for (const QueueEntry &entry : _queue->snapshot(Domain::Session)) {
        if (entry.lifecycle != Lifecycle::Queued || !entry.transferManifestEngaged || entry.held
            || entry.blocked.isBlocked() || entry.slot != Slot::None)
            continue;
        if (askNothingLeft(entry) == NothingLeft::StoreFailed) {
            enterTechnicalPause(QLatin1String(kStepStoreFailed));
            return false;
        }
    }
    return true;
}

void QueueScheduler::endLocalFinalization()
{
    _localFinalization = 0;
    _localFinalizationRun.clear();
}

void QueueScheduler::finalizeAgain()
{
    const QHash<qint64, QString> again = std::exchange(_finalizeAgain, {});
    for (auto it = again.cbegin(); it != again.cend(); ++it)
        if (isCurrent(it.key(), it.value())) {
            _awaitingF2.insert(it.key());
            _executor->finalize(it.key(), it.value());
        }
}

void QueueScheduler::dropStaleLocalFinalization(qint64 postId, const QString &runId)
{
    // Its entry gone or renewed meanwhile: no F3 for that run, its runtime
    // just goes, and the next one may start (lot C6.5).
    if (_localFinalization == postId && _localFinalizationRun == runId)
        _executor->abandonPlanning(postId, runId);
}

// --- "post now" -------------------------------------------------------------------

bool QueueScheduler::handleIntent()
{
    const PostNowIntent intent = _queue->intent();
    if (intent.isNull())
        return false;
    const QueueEntry *active = _queue->activeEntry();
    const bool activeMatches = active && active->runId == intent.activeRunId
        && active->lifecycle == Lifecycle::Posting;
    if (intent.state == PostNowIntent::State::Switching) {
        // A switch whose stop could not be written is asked again.
        if (activeMatches && !_pendingStops.contains(active->postId))
            requestStop(QueueEntry(*active), PendingStop::SwitchActive, Disposition::Keep);
        return false;
    }
    if (!activeMatches) {
        if (!_queue->engineDropIntent(QStringLiteral("active_changed")))
            enterTechnicalPause(QStringLiteral("store_failed"));
        return false;
    }
    if (!_queue->intentTargetValid()) {
        if (!_queue->engineDropIntent(QStringLiteral("target_invalid")))
            enterTechnicalPause(QStringLiteral("store_failed"));
        return false;
    }
    const QueueEntry *target = _queue->find(intent.targetPostId);
    if (!target->isReady()) {
        // The target needs the preparation slot: a speculative preparation
        // gives way, but only once the target is known to fit.
        const QueueEntry *prep = _queue->entryInSlot(Slot::Preparation);
        if (prep && prep->postId != target->postId && !_pendingStops.contains(prep->postId)) {
            if (planSpace(*target, prep->postId).fit.fits)
                requestStop(*prep, PendingStop::Preempt, Disposition::Keep);
            else
                _spaceShort = true; // looked at again as room comes back (review 66b.5)
        }
        return false;
    }
    if (_queue->isPaused() || _closing)
        return false;
    // A target with nothing left to send is finalized beside the transfer,
    // never by interrupting it (C6.5d): the intent goes, the active stays.
    if (_nothingLeft && target->lifecycle == Lifecycle::Queued && target->transferManifestEngaged
        && !target->held && !target->blocked.isBlocked() && target->slot == Slot::None) {
        const qint64 targetId = target->postId;
        switch (askNothingLeft(QueueEntry(*target))) {
        case NothingLeft::SomethingLeft: break;
        case NothingLeft::StoreFailed:
            enterTechnicalPause(QLatin1String(kStepStoreFailed));
            return false;
        case NothingLeft::Finalizing:
        case NothingLeft::Blocked:
            if (_queue->intent().targetPostId == targetId
                && !_queue->engineDropIntent(QStringLiteral("nothing_left")))
                enterTechnicalPause(QStringLiteral("store_failed"));
            scheduleReevaluate();
            return false;
        }
        // Asked again: what it read may have moved the queue meanwhile.
        active = _queue->activeEntry();
        target = _queue->find(targetId);
        if (!active || !target || active->runId != intent.activeRunId
            || active->lifecycle != Lifecycle::Posting)
            return false;
    }
    if (_preflight) {
        const qint64 activeId = active->postId;
        const Admission admission = _preflight(*target, *active);
        if (admission == Admission::Wait)
            return false;
        if (admission == Admission::Blocked) {
            if (!_queue->engineDropIntent(QStringLiteral("vpn_unavailable")))
                enterTechnicalPause(QStringLiteral("store_failed"));
            return false;
        }
        // Its handlers may change the queue: everything is checked again.
        active = _queue->activeEntry();
        if (_closing || _technicalPause || !active || active->postId != activeId
            || active->lifecycle != Lifecycle::Posting || _queue->intent().isNull())
            return false;
    }
    const QueueEntry activeCopy = *active;
    if (!_queue->engineSetIntentSwitching()) {
        enterTechnicalPause(QStringLiteral("store_failed"));
        return false;
    }
    return requestStop(activeCopy, PendingStop::SwitchActive, Disposition::Keep);
}

// --- preparation ---------------------------------------------------------------------

int QueueScheduler::preparedCount() const
{
    int n = 0;
    for (const QueueEntry &entry : _queue->snapshot(Domain::Session))
        if (entry.lifecycle == Lifecycle::Prepared)
            ++n;
    return n;
}

QueueScheduler::SpacePlan QueueScheduler::planSpace(const QueueEntry &entry, qint64 leaving) const
{
    // Its sources measured now: one that grew since its admission counts.
    const qint64 measured = _budget.measureSources ? _budget.measureSources(entry) : -1;
    qint64 estimate = QueueResourceGuard::estimate(entry, measured);
    // No less than what a tool that ran out of room proved it needs.
    if (estimate >= 0)
        estimate = qMax(estimate, _spaceFloors.value(entry.postId));
    const QString root = _budget.rootFor ? _budget.rootFor(entry, estimate) : QString();
    return planSpaceAt(entry, estimate, root, leaving);
}

QueueScheduler::SpacePlan QueueScheduler::planSpaceAt(const QueueEntry &entry,
                                                      qint64 estimate,
                                                      const QString &root,
                                                      qint64 leaving) const
{
    SpacePlan plan;
    plan.estimate = estimate;
    plan.root = root;
    if (!_budget.freeBytes) {
        plan.fit.fits = true; // unlimited
        return plan;
    }
    QueueResourceGuard guard(_budget.storageOf, _budget.freeBytes, _budget.marginBytes);
    // What this session's preparation under way has still to write is not
    // free; what it wrote already is out of the free space. One about to stop
    // (@p leaving) writes nothing more.
    const QueueEntry *prep = _queue->entryInSlot(Slot::Preparation);
    if (prep && prep->postId != entry.postId && prep->postId != leaving
        && !prep->artifacts.isNull()) {
        HeldSet running;
        running.setId = prep->artifacts.id;
        running.postId = prep->postId;
        running.root = prep->artifacts.root;
        running.bytes = _preparedBytes.value(prep->postId);
        running.preparing = true;
        running.expected = _preparationEstimates.value(prep->postId,
                                                       QueueResourceGuard::estimate(*prep));
        guard.setHeldSets({ running });
    }
    plan.fit = guard.fits(estimate, root);
    return plan;
}

BlockReason QueueScheduler::resourcesBlock(const SpacePlan &plan)
{
    return { QLatin1String(kResourcesBlock),
             { { QStringLiteral("required"), plan.fit.required },
               { QStringLiteral("free"), plan.fit.free },
               { QStringLiteral("upcoming"), plan.fit.upcoming },
               { QStringLiteral("root"), plan.root } } };
}

bool QueueScheduler::liftResourceBlocks()
{
    for (qint64 id : _queue->order(Domain::Session)) {
        const QueueEntry *entry = _queue->find(id);
        if (!entry || entry->blocked.code != QLatin1String(kResourcesBlock)
            || entry->slot != Slot::None)
            continue;
        if (!planSpace(*entry).fit.fits) {
            _spaceShort = true; // still short: looked at again later
            continue;
        }
        // One at a time: the next one is weighed with this one's room taken.
        if (!_queue->engineUnblock(id, QLatin1String(kResourcesBlock))) {
            enterTechnicalPause(QStringLiteral("store_failed"));
            return false;
        }
        return true;
    }
    return true;
}

void QueueScheduler::recheckSpaceLater()
{
    if (_spaceShort && !_spaceRecheck->isActive())
        _spaceRecheck->start();
}

std::optional<BlockReason> QueueScheduler::shortOfSpaceAfterFailure(const QueueEntry &entry)
{
    // Its tool proven stopped and what it wrote gone as keepRar says: only a
    // preparation that would not fit now is short of room, not every failure.
    if (!_budget.freeBytes || entry.artifacts.isNull())
        return std::nullopt;
    const qint64 estimate = _preparationEstimates.value(entry.postId,
                                                        QueueResourceGuard::estimate(entry));
    const SpacePlan plan = planSpaceAt(entry, estimate, entry.artifacts.root);
    if (plan.fit.fits)
        return std::nullopt;
    _spaceShort = true;
    return resourcesBlock(plan);
}

QList<PrepStep> QueueScheduler::stepsFor(const QueueEntry &entry) const
{
    QList<PrepStep> steps;
    if (entry.options.job.doCompress)
        steps << PrepStep::Compress;
    if (entry.options.job.doPar2)
        steps << PrepStep::Par2;
    steps << PrepStep::Collect; // NFO copy and explicit list of files to publish
    return steps;
}

ArtifactSetRef QueueScheduler::newArtifactSet(const QueueEntry &entry, const QString &root) const
{
    ArtifactSetRef set;
    set.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    set.generation = entry.lastGeneration + 1;
    set.recipeRevision = entry.recipeRevision;
    set.root = root;
    return set;
}

const QueueEntry *QueueScheduler::requiredPreparation() const
{
    const PostNowIntent &intent = _queue->intent();
    if (!intent.isNull() && _queue->intentTargetValid()) {
        const QueueEntry *target = _queue->find(intent.targetPostId);
        if (target->lifecycle == Lifecycle::Queued && target->needsPreparation())
            return target;
    }
    // With a transfer running, preparing what comes next is anticipation, under
    // budget. With the transfer slot idle, the head's preparation is required:
    // the head is never starved by the count of prepared entries.
    if (_queue->activeEntry())
        return nullptr;
    const QueueEntry *head = _queue->headEntry();
    if (head && head->lifecycle == Lifecycle::Queued && head->needsPreparation())
        return head;
    return nullptr;
}

const QueueEntry *QueueScheduler::speculativePreparation() const
{
    // Anticipation waits for the current transfer to have really started.
    const QueueEntry *active = _queue->activeEntry();
    if (active && !_startedRuns.contains(active->runId))
        return nullptr;
    for (qint64 id : _queue->order(Domain::Session)) {
        const QueueEntry *entry = _queue->find(id);
        if (entry->isEligible() && entry->lifecycle == Lifecycle::Queued
            && entry->needsPreparation())
            return entry;
    }
    return nullptr;
}

void QueueScheduler::startPreparation()
{
    const QueueEntry *candidate = requiredPreparation();
    const bool required = candidate != nullptr;
    if (!candidate)
        candidate = speculativePreparation();
    if (!candidate || (!required && preparedCount() >= _budget.preparedMax))
        return;
    const qint64 postId = candidate->postId;
    // Never archived with the archiver's defaults in place of arguments its
    // recipe could not keep, whatever brought it here (a restoration, a
    // duplicate): entered again first (reviews 66b.2, 69.1).
    if (candidate->options.job.doCompress
        && candidate->options.omittedFields.contains(QLatin1String("rarArgs"))) {
        if (!_queue->engineBlock(postId,
                                 { QStringLiteral("options_reentry"), {} },
                                 Lifecycle::Queued))
            enterTechnicalPause(QStringLiteral("store_failed"));
        return;
    }
    // Never a deletion to make room: it waits for it (lot C6.8). Only the
    // required one says so, blocked until it fits; anticipation just waits.
    const SpacePlan plan = planSpace(*candidate);
    if (!plan.fit.fits) {
        _spaceShort = true;
        if (required && !_queue->engineBlock(postId, resourcesBlock(plan), Lifecycle::Queued))
            enterTechnicalPause(QStringLiteral("store_failed"));
        return;
    }
    const ArtifactSetRef set = newArtifactSet(*candidate, plan.root);
    const QList<PrepStep> steps = stepsFor(*candidate);
    if (!_queue->engineBeginPreparation(postId, set)) {
        enterTechnicalPause(QStringLiteral("store_failed"));
        return;
    }
    _remainingSteps.insert(postId, steps);
    _preparedBytes.insert(postId, 0);
    _preparationEstimates.insert(postId, plan.estimate);
    continuePreparation(*_queue->find(postId));
}

void QueueScheduler::continuePreparation(const QueueEntry &entry)
{
    if (_stepRunning == entry.postId || _pendingStops.contains(entry.postId))
        return;
    const QList<PrepStep> steps = _remainingSteps.value(entry.postId);
    if (steps.isEmpty())
        return;
    _stepRunning = entry.postId;
    _executor->prepareStep(entry.postId, entry.runId, entry.artifacts.id, steps.first());
}

void QueueScheduler::onStepFinished(qint64 postId,
                                    const QString &runId,
                                    const QString &setId,
                                    PrepStep step,
                                    bool ok,
                                    const QString &error,
                                    qint64 bytes)
{
    const QueueEntry *entry = _queue->find(postId);
    if (!entry || entry->runId != runId || entry->artifacts.id != setId)
        return; // acknowledgement of a replaced run or artifact set
    if (_stepRunning == postId)
        _stepRunning = 0;
    if (_pendingStops.contains(postId))
        return; // its quiescence decides
    if (!ok && holdsWhatOnlyItsRuntimeSettles(postId, runId, error))
        return;
    if (!ok && stepErrorIs(error, kStepStoreFailed)) {
        // Refused by the history, not by the post: it is kept for a new
        // attempt, and the queue waits for the history.
        applyInOrder([this, postId, runId] {
            return !isCurrent(postId, runId)
                || recordQuiesced(postId, runId, PendingStop::Technical, false, false, 0);
        });
        enterTechnicalPause(QLatin1String(kStepStoreFailed));
        scheduleReevaluate();
        return;
    }
    applyInOrder([this, postId, runId, setId, step, ok, error, bytes] {
        const QueueEntry *current = _queue->find(postId);
        if (!current || current->runId != runId || current->artifacts.id != setId)
            return true; // replaced meanwhile: nothing left to record
        return recordStep(postId, step, ok, error, bytes);
    });
    scheduleReevaluate();
}

//! Local progress changes only once the durable transition went through.
bool QueueScheduler::recordStep(qint64 postId,
                                PrepStep step,
                                bool ok,
                                const QString &error,
                                qint64 bytes)
{
    QList<PrepStep> steps = _remainingSteps.value(postId);
    if (!steps.isEmpty() && steps.first() == step)
        steps.removeFirst();
    const qint64 total = _preparedBytes.value(postId) + bytes;
    if (ok && !steps.isEmpty()) {
        _remainingSteps.insert(postId, steps);
        _preparedBytes.insert(postId, total);
        return true;
    }
    bool written = false;
    const bool settled = !_executor->holdsUnsettledWork(postId);
    // A tool that ran out of room: the post waits for it, never fails (C6.8).
    // Seen by the tool itself before its partial files went, it waits for
    // more than it wrote, so that the same attempt does not start again at
    // once (review 66b.1); otherwise, for a preparation that no longer fits.
    std::optional<BlockReason> shortOfSpace;
    if (!ok && settled && stepErrorIs(error, kStepOutOfSpace)) {
        const qint64 wrote = qMax<qint64>(0, error.section(QStringLiteral(": "), 1).toLongLong());
        // Twice what it last waited for if it ran out again: never the same
        // attempt over and over (review 69.3).
        const qint64 floor = qMax(QueueResourceGuard::saturatedAdd(wrote, wrote / 10 + 1),
                                  QueueResourceGuard::saturatedAdd(_spaceFloors.value(postId),
                                                                   _spaceFloors.value(postId)));
        _spaceFloors.insert(postId, floor);
        _spaceShort = true;
        shortOfSpace = resourcesBlock(planSpace(*_queue->find(postId)));
    } else if (!ok && settled && step != PrepStep::Collect) {
        shortOfSpace = shortOfSpaceAfterFailure(*_queue->find(postId));
    }
    if (shortOfSpace) {
        written = _queue->engineBlock(postId, *shortOfSpace, Lifecycle::Queued);
    } else if (!ok && _preparationFailure == PreparationFailure::Retire && settled) {
        written = _queue->engineFailPreparation(postId, step, error);
    } else if (!ok) {
        // Kept, blocked, for "Resolve…": a missing tool, or a tool that failed.
        const QString code = stepErrorIs(error, kStepToolMissing)
            ? QLatin1String(kStepToolMissing)
            : QStringLiteral("preparation_failed");
        written = _queue->engineBlock(postId,
                                      { code,
                                        { { QStringLiteral("step"), static_cast<int>(step) },
                                          { QStringLiteral("error"), error } } },
                                      Lifecycle::Queued);
    } else {
        ArtifactSetRef set = _queue->find(postId)->artifacts;
        set.bytes = total;
        written = _queue->engineRecordPrepared(postId, set);
    }
    if (!written)
        return false;
    _remainingSteps.remove(postId);
    _preparedBytes.remove(postId);
    _preparationEstimates.remove(postId);
    if (ok)
        _spaceFloors.remove(postId); // prepared: what it needed is known now
    return true;
}

// --- transfer ---------------------------------------------------------------------------

void QueueScheduler::activateHead()
{
    if (_queue->activeEntry())
        return;
    const QueueEntry *head = _queue->headEntry();
    if (!head || !head->isReady())
        return; // strict order: never start a ready entry behind a head still preparing
    const qint64 postId = head->postId;
    if (_admission) {
        const Admission admission = _admission(*head);
        // Its handlers may change the queue (a refused VPN closes it): look again.
        head = _queue->find(postId);
        if (!head || admission == Admission::Wait)
            return;
        if (admission == Admission::Blocked) {
            if (!_queue->engineBlock(postId,
                                     { QStringLiteral("vpn_unavailable"), {} },
                                     head->lifecycle))
                enterTechnicalPause(QStringLiteral("store_failed"));
            return;
        }
        if (_closing || _technicalPause || _queue->isPaused() || _queue->activeEntry()
            || !head->isReady())
            return;
    }
    const QString setId = head->artifacts.id;
    if (!_queue->engineActivate(postId)) {
        enterTechnicalPause(QStringLiteral("store_failed"));
        return; // no transfer starts without its durable activation
    }
    _executor->activate(postId, _queue->find(postId)->runId, setId);
}

void QueueScheduler::onTransferFinished(qint64 postId,
                                        const QString &runId,
                                        const AttemptResult &result)
{
    if (!isCurrent(postId, runId))
        return;
    historyHeld(postId);
    // The writes it let go on may have changed the queue: checked again.
    if (!isCurrent(postId, runId))
        return;
    // Nothing sent, the history at fault (lot C5.8): no result is recorded,
    // the post is kept for a new attempt and the queue waits for the history.
    if (result.storeFailed && !result.transferred) {
        // Its set is kept, with what it says of the transfer: the next attempt
        // checks the same files again (lot C5.8).
        const QueueEntry *entry = _queue->find(postId);
        const bool manifest = entry->transferManifestEngaged;
        const bool prepared = !entry->artifacts.isNull();
        applyInOrder([this, postId, runId, manifest, prepared] {
            if (!isCurrent(postId, runId))
                return true;
            if (manifest || !prepared)
                return recordQuiesced(postId, runId, PendingStop::Technical, manifest, true, 0);
            // Never sent: Prepared again with the same set, never prepared anew.
            if (!_queue->engineReturnToPrepared(postId, runId))
                return false;
            _pendingStops.remove(postId);
            return true;
        });
        enterTechnicalPause(QLatin1String(kStepStoreFailed));
        scheduleReevaluate();
        return;
    }
    // F1 and the move to Finalizing together; F2 is asked only once F1 holds.
    applyInOrder([this, postId, runId, result] {
        if (!isCurrent(postId, runId))
            return true;
        AttemptResult attempt = result;
        attempt.postId = postId;
        attempt.runId = runId;
        if (!_queue->engineRecordResult(attempt))
            return false;
        // Its result written first: a stop asked since is moot, whenever its
        // answer comes (lot C6.5).
        _pendingStops.remove(postId);
        // A "post now" switching on it lets go, even when its stop was never
        // asked (lot C6.5).
        const PostNowIntent intent = _queue->intent();
        if (!intent.isNull() && intent.state == PostNowIntent::State::Switching
            && intent.activeRunId == runId
            && !_queue->engineDropIntent(QStringLiteral("active_finished")))
            return false;
        _awaitingF2.insert(postId);
        _executor->finalize(postId, runId);
        return true;
    });
}

void QueueScheduler::onFinalized(qint64 postId, const QString &runId, bool ok, const QString &error)
{
    _awaitingF2.remove(postId); // answered: what waited for it may start
    if (!isCurrent(postId, runId)) {
        dropStaleLocalFinalization(postId, runId);
        return;
    }
    applyInOrder([this, postId, runId, ok, error] {
        if (!isCurrent(postId, runId)) {
            dropStaleLocalFinalization(postId, runId);
            return true;
        }
        if (ok) {
            // F3: only now may its post commands, upload and cleanup run.
            if (!_queue->engineFinishFinalization(postId, runId, FinalizationStep::Kind::Complete))
                return false;
            _executor->completeLocalWork(postId, runId);
            return true;
        }
        const bool local = _localFinalization == postId;
        if (local)
            endLocalFinalization();
        // The history could not be read or written: the queue waits, the
        // finalization is asked again once it goes on (lot C6.5), a local one
        // when it is taken up again, a transfer's (it keeps its slot) here.
        if (stepErrorIs(error, kStepStoreFailed)) {
            enterTechnicalPause(QLatin1String(kStepStoreFailed));
            if (!local)
                _finalizeAgain.insert(postId, runId);
            return true;
        }
        return _queue->engineBlock(postId,
                                   { QStringLiteral("finalization_failed"),
                                     { { QStringLiteral("error"), error } } },
                                   Lifecycle::Finalizing);
    });
    scheduleReevaluate();
}

// --- stops --------------------------------------------------------------------------------

bool QueueScheduler::requestStop(const QueueEntry &entry, PendingStop why, Disposition disposition)
{
    const qint64 postId = entry.postId;
    const QString runId = entry.runId;
    if (!_queue->engineSetLifecycle(postId, Lifecycle::Quiescing, entry.slot)) {
        enterTechnicalPause(QStringLiteral("store_failed"));
        return false; // the runtime is only asked once Quiescing is durable
    }
    _pendingStops.insert(postId, why);
    _executor->interrupt(postId, runId, disposition);
    return true;
}

void QueueScheduler::onQuiesced(qint64 postId,
                                const QString &runId,
                                bool ok,
                                bool manifestEngaged,
                                qint64 activeMs)
{
    const QueueEntry *entry = _queue->find(postId);
    if (!entry) {
        _pendingStops.remove(postId); // gone since: nothing left to stop
        return;
    }
    if (entry->runId != runId)
        return;
    historyHeld(postId);
    // The writes it let go on may have changed the queue: read again.
    entry = _queue->find(postId);
    if (!entry || entry->runId != runId)
        return;
    const bool wasTransfer = entry->slot == Slot::Transfer;
    // A runtime that stopped on its own (technical failure) keeps its entry.
    const PendingStop why = _pendingStops.value(postId, PendingStop::Technical);
    if (_stepRunning == postId)
        _stepRunning = 0;
    if (!ok) {
        holdUnprovenStop(postId, runId, why, QStringLiteral("quiesce_failed"));
        return;
    }
    applyInOrder([this, postId, runId, why, manifestEngaged, wasTransfer, activeMs] {
        return !isCurrent(postId, runId)
            || recordQuiesced(postId, runId, why, manifestEngaged, wasTransfer, activeMs);
    });
    if (_stuck.remove(postId) && _stuck.isEmpty())
        retryAfterTechnicalPause(); // the stop is proven after all
    scheduleReevaluate();
}

//! A failed step whose runtime still holds what only it can settle (a tool
//! not proven stopped, a source aside, a record the history refused), or
//! says so: held like an unproven stop, with its slot, set and runtime, so
//! that neither a removal, a retirement nor a close lets go of it (lot C5.7).
bool QueueScheduler::holdsWhatOnlyItsRuntimeSettles(qint64 postId,
                                                    const QString &runId,
                                                    const QString &error)
{
    QString reason;
    if (stepErrorIs(error, kStepToolUnproven))
        reason = QLatin1String(kStepToolUnproven);
    else if (stepErrorIs(error, kStepSourcesPending))
        reason = QStringLiteral("sources_pending_recovery");
    else if (_executor->holdsUnsettledWork(postId))
        reason = stepErrorIs(error, kStepStoreFailed) ? QLatin1String(kStepStoreFailed)
                                                      : QStringLiteral("sources_pending_recovery");
    if (reason.isEmpty())
        return false;
    holdUnprovenStop(postId, runId, PendingStop::Technical, reason);
    return true;
}

//! Stop not proven: the runtime may still write. It keeps its slot, nothing
//! is cleaned up, and the whole queue waits.
void QueueScheduler::holdUnprovenStop(qint64 postId,
                                      const QString &runId,
                                      PendingStop why,
                                      const QString &reason)
{
    _pendingStops.insert(postId, why);
    _stuck.insert(postId);
    applyInOrder([this, postId, runId, reason] {
        return !isCurrent(postId, runId) || _queue->engineMarkStuck(postId, { reason, {} });
    });
    enterTechnicalPause(reason);
}

bool QueueScheduler::recordQuiesced(qint64 postId,
                                    const QString &runId,
                                    PendingStop why,
                                    bool manifest,
                                    bool wasTransfer,
                                    qint64 activeMs)
{
    // Its transfer ended on its own first, its result written: the stop asked
    // since is moot, settled with no write, and so is a "post now" switching
    // on it (lot C6.5).
    const QueueEntry *entry = _queue->find(postId);
    if (entry && entry->runId == runId && entry->lifecycle == Lifecycle::Finalizing
        && why != PendingStop::CancelPreparation) {
        const PostNowIntent intent = _queue->intent();
        if (!intent.isNull() && intent.state == PostNowIntent::State::Switching
            && intent.activeRunId == runId
            && !_queue->engineDropIntent(QStringLiteral("active_finished")))
            return false;
        _pendingStops.remove(postId);
        return true;
    }
    bool written = false;
    // A kept run ends interrupted with its transfer time; its successor resumes
    // the transfer manifest when one was engaged (plan_queue.md §6.2).
    switch (why) {
    case PendingStop::SwitchActive: written = _queue->engineCommitSwitch(manifest, activeMs); break;
    case PendingStop::Hold:
        written = _queue
                      ->engineKeepForRestart(postId, runId, activeMs, manifest, true, wasTransfer);
        break;
    case PendingStop::Preempt:
        written = _queue->engineKeepForRestart(postId, runId, activeMs, manifest, false, false);
        break;
    case PendingStop::Technical:
        written = _queue
                      ->engineKeepForRestart(postId, runId, activeMs, manifest, false, wasTransfer);
        break;
    case PendingStop::CancelPreparation: written = _queue->engineRetire(postId); break;
    }
    if (!written)
        return false;
    _pendingStops.remove(postId);
    _remainingSteps.remove(postId);
    _preparedBytes.remove(postId);
    _preparationEstimates.remove(postId);
    return true;
}

void QueueScheduler::keepRunningForClose(bool letTransferFinish)
{
    _closing = true;
    // Writes still wait (an F1, maybe): an entry may look Posting while its
    // runtime already finalizes. No stop is asked on a state not known.
    if (_technicalPause)
        return;
    // A "post now" not yet switching is dropped; a switch under way ends as a
    // switch, and nothing starts after it while closing.
    const PostNowIntent intent = _queue->intent();
    if (!intent.isNull() && intent.state == PostNowIntent::State::Pending
        && !_queue->engineDropIntent(QStringLiteral("closing"))) {
        enterTechnicalPause(QStringLiteral("store_failed"));
        return;
    }
    for (const QueueEntry &entry : _queue->snapshot(Domain::Session)) {
        if (_pendingStops.contains(entry.postId))
            continue;
        // A switch whose stop could not be written is asked again as a switch.
        if (entry.lifecycle == Lifecycle::Posting && intent.state == PostNowIntent::State::Switching
            && entry.runId == intent.activeRunId) {
            if (!requestStop(entry, PendingStop::SwitchActive, Disposition::Keep))
                return;
            continue;
        }
        // Kept as after a technical stop: not held, a transfer keeps its archives.
        const bool stops = entry.lifecycle == Lifecycle::Preparing
            || (entry.lifecycle == Lifecycle::Posting && !letTransferFinish);
        if (stops && !requestStop(entry, PendingStop::Technical, Disposition::Keep))
            return; // the technical pause tells the close it failed
    }
}

void QueueScheduler::cancelClose()
{
    _closing = false;
    scheduleReevaluate();
}

//! Its outcome reported, so the history holds what it confirmed: the last one
//! waiting lets the queue go on, as nothing else holds it (lot C6.5).
void QueueScheduler::historyHeld(qint64 postId)
{
    // Only a pause that waited for nothing else: another failure is lifted as
    // it always was, by the user (lot C6.5).
    if (_awaitingHistory.remove(postId) && _awaitingHistory.isEmpty()
        && _technicalReason == QLatin1String(kHistoryFlushPending))
        retryAfterTechnicalPause();
}

void QueueScheduler::enterTechnicalPause(const QString &reason)
{
    if (_technicalPause) {
        // Waiting for the history to hold what was sent never hides another
        // failure: that one is said, as itself (lot C6.5).
        if (_technicalReason == QLatin1String(kHistoryFlushPending)
            && reason != QLatin1String(kHistoryFlushPending)) {
            _technicalReason = reason;
            emit technicalPauseChanged(true, reason);
        }
        return;
    }
    _technicalPause = true;
    _technicalReason = reason;
    emit technicalPauseChanged(true, reason);
}

void QueueScheduler::applyInOrder(std::function<bool()> write)
{
    if (_waitingWrites.isEmpty() && write())
        return;
    _waitingWrites << std::move(write);
    enterTechnicalPause(QStringLiteral("store_failed"));
}

void QueueScheduler::retryAfterTechnicalPause()
{
    while (!_waitingWrites.isEmpty()) {
        if (!_waitingWrites.first()())
            return; // still failing: the pause stays
        _waitingWrites.removeFirst();
    }
    if (!_technicalPause || !_stuck.isEmpty() || !_awaitingHistory.isEmpty())
        return; // an unproven stop, or an outcome the history cannot hold yet, keeps it waiting
    _technicalPause = false;
    _technicalReason.clear();
    emit technicalPauseChanged(false, {});
    scheduleReevaluate();
}

void QueueScheduler::onRuntimeActionRequested(qint64 postId, RuntimeRequest request)
{
    const QueueEntry *entry = _queue->find(postId);
    if (!entry || _pendingStops.contains(postId))
        return;
    const QueueEntry copy = *entry;
    switch (request) {
    case RuntimeRequest::HoldInterrupt:
        if (copy.hasRuntime())
            requestStop(copy, PendingStop::Hold, Disposition::Keep);
        break;
    case RuntimeRequest::CancelPreparation:
        if (copy.slot == Slot::Preparation)
            requestStop(copy, PendingStop::CancelPreparation, Disposition::Keep);
        break;
    case RuntimeRequest::StopTransfer:
        if (copy.slot != Slot::Transfer)
            break;
        if (!_queue->engineSetLifecycle(postId, Lifecycle::Quiescing, Slot::Transfer)) {
            enterTechnicalPause(QStringLiteral("store_failed"));
            break;
        }
        _executor->interrupt(postId, copy.runId, Disposition::Stop);
        break;
    case RuntimeRequest::RetryFinalization:
        // unblocked while it retries
        if (!_queue->engineBlock(postId, {}, Lifecycle::Finalizing)) {
            enterTechnicalPause(QStringLiteral("store_failed"));
            break;
        }
        // A blocked finalization holds no slot: unblocked, it is retried as a
        // local one, under the same guards, one at a time (lot C6.5).
        scheduleReevaluate();
        break;
    case RuntimeRequest::AbandonPlanning:
        // Facts kept, no deliverable, nothing after: the runtime just goes.
        if (!_queue->engineFinishFinalization(postId,
                                              copy.runId,
                                              FinalizationStep::Kind::Abandon)) {
            enterTechnicalPause(QStringLiteral("store_failed"));
            break;
        }
        _executor->abandonPlanning(postId, copy.runId);
        break;
    }
}

void QueueScheduler::onPausedChanged(bool paused)
{
    const QueueEntry *active = _queue->activeEntry();
    if (paused && active && active->lifecycle == Lifecycle::Posting) {
        _executor->pauseTransfer(active->postId);
        _pausedTransfer = active->postId;
    } else if (!paused && _pausedTransfer != 0) {
        if (active && active->postId == _pausedTransfer)
            _executor->resumeTransfer(_pausedTransfer);
        _pausedTransfer = 0;
    }
    scheduleReevaluate();
}

} // namespace queue
