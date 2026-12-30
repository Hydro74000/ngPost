// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The only authority that starts work (invariant 9, plan_queue.md §3.4):
//   - one transfer slot, given in strict order to the first eligible entry,
//     and only when that entry is ready;
//   - one preparation slot: first the preparation the head (or the "post
//     now" target) requires, otherwise a speculative one under budget;
//   - the "post now" intent: prepare the target while the active entry keeps
//     posting, then interrupt-and-keep the active one and switch.
//
// Runtimes are reached through a QueueExecutor; every acknowledgement is
// checked against the run it was issued for.
//
//========================================================================

#ifndef QUEUE_QUEUESCHEDULER_H
#define QUEUE_QUEUESCHEDULER_H

#include "queue/PostQueue.h"
#include "queue/QueueExecutor.h"
#include "queue/QueueResourceGuard.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>

#include <functional>
#include <optional>

class QTimer;

namespace queue
{

class QueueScheduler : public QObject
{
    Q_OBJECT

public:
    //! Answer of the VPN gate for the entry about to transfer.
    enum class Admission {
        Proceed,
        Wait,
        Blocked
    };

    //! What a failed preparation step does to its entry. Block keeps it,
    //! durably, for a retry from the queue view; Retire ends it as failed, as
    //! long as no view can show a blocked entry (plan_queue.md, until C7a).
    enum class PreparationFailure {
        Block,
        Retire
    };

    //! The temporary space (lot C6.8, see QueueResourceGuard).
    struct Budget
    {
        int preparedMax = 2;                       //!< QUEUE_PREPARED_MAX
        qint64 marginBytes = 1024LL * 1024 * 1024; //!< QUEUE_TMP_MARGIN
        //! Free bytes under a temporary root, -1 when it cannot be told;
        //! unset means "unlimited".
        std::function<qint64(const QString &root)> freeBytes;
        //! The file system holding a root; unset: each root its own.
        QueueResourceGuard::StorageOf storageOf;
        //! Temporary root a preparation of an entry would write @p estimate
        //! bytes under (TMP_DIR or TMP_RAM).
        std::function<QString(const QueueEntry &entry, qint64 estimate)> rootFor;
        //! The size of an entry's sources now, -1 unknown; unset: the size
        //! recorded at its admission.
        std::function<qint64(const QueueEntry &entry)> measureSources;
        //! How often, while space is short, a preparation is looked at again.
        int recheckMs = 60 * 1000;
    };

    QueueScheduler(PostQueue *queue,
                   QueueExecutor *executor,
                   Budget budget,
                   QObject *parent = nullptr);

    const Budget &budget() const { return _budget; }
    //! For the next preparations: one under way, or done, stays.
    void setRoom(int preparedMax, qint64 marginBytes);
    void setAdmission(std::function<Admission(const QueueEntry &)> admission);
    void setPreparationFailurePolicy(PreparationFailure policy) { _preparationFailure = policy; }
    //! Side-effect free VPN check of a "post now" switch; Blocked drops the intent.
    void setSwitchPreflight(
        std::function<Admission(const QueueEntry &target, const QueueEntry &active)> preflight);

    //! A queue write failed: nothing new starts until retryAfterTechnicalPause()
    //! has applied every acknowledgement left waiting. Distinct from the user's
    //! pause, which the queue itself records.
    bool isTechnicallyPaused() const { return _technicalPause; }
    //! A close that keeps the queue: nothing new starts, every running
    //! preparation, and the transfer unless @p letTransferFinish, is stopped
    //! and kept for a restart; engaged finalizations go on. Unlike a pause, a
    //! transfer left to finish is not held.
    void keepRunningForClose(bool letTransferFinish = false);
    //! The close failed: the queue may start things again (once resumed).
    void cancelClose();
    bool isClosing() const { return _closing; }
    QString technicalPauseReason() const { return _technicalReason; }
    //! A finalization repaired without any transfer is under way (lot C6.5): a
    //! close waits for it as for a runtime.
    bool hasLocalFinalization() const { return _localFinalization != 0; }
    //! Asked of each engaged queued entry before any activation (lot C6.5).
    void setNothingLeftCheck(std::function<NothingLeft(const QueueEntry &)> check)
    {
        _nothingLeft = std::move(check);
    }
    //! Cancel all: every finalization still waiting to start (no slot, not
    //! under way, blocked or not) is abandoned, its facts kept (lot C6.5);
    //! false when that could not be written (the queue then waits).
    bool abandonWaitingFinalizations();

signals:
    void technicalPauseChanged(bool paused, const QString &reason);

public slots:
    //! Looks at the queue and starts what may start. Idempotent.
    void reevaluate();
    //! Applies, in order, the acknowledgements a failed write left waiting; the
    //! technical pause ends once they all went through.
    void retryAfterTechnicalPause();

private slots:
    void scheduleReevaluate();
    void onStepFinished(qint64 postId,
                        const QString &runId,
                        const QString &setId,
                        queue::PrepStep step,
                        bool ok,
                        const QString &error,
                        qint64 bytes);
    void onTransferFinished(qint64 postId,
                            const QString &runId,
                            const queue::AttemptResult &result);
    void onFinalized(qint64 postId, const QString &runId, bool ok, const QString &error);
    void onQuiesced(qint64 postId,
                    const QString &runId,
                    bool ok,
                    bool manifestEngaged,
                    qint64 activeMs);
    void onRuntimeActionRequested(qint64 postId, queue::RuntimeRequest request);
    void onPausedChanged(bool paused);

private:
    //! Why a runtime was asked to stop, to know what its quiescence means.
    enum class PendingStop {
        Hold,
        SwitchActive,
        Preempt,
        CancelPreparation,
        Technical
    };

    bool handleIntent();
    void continuePreparation(const QueueEntry &entry);
    void startPreparation();
    void activateHead();
    //! An entry left Finalizing without its runtime (a restored queue): its
    //! NZB published again from the history, no transfer, one at a time.
    void startLocalFinalization();
    //! Engaged queued entries with nothing left to send go to their local
    //! finalization, never to a transfer; false on a store failure.
    bool finalizeWhatHasNothingLeft();
    //! The nothing-left check of engaged queued @p entry, "something left"
    //! remembered for its run and revision (lot C6.5d).
    NothingLeft askNothingLeft(const QueueEntry &entry);
    void endLocalFinalization();
    void finalizeAgain();
    void dropStaleLocalFinalization(qint64 postId, const QString &runId);
    const QueueEntry *requiredPreparation() const;
    const QueueEntry *speculativePreparation() const;
    //! Where a preparation of @p entry would write, how much, and whether it
    //! fits there, the preparation of @p leaving (about to stop) left out.
    struct SpacePlan
    {
        qint64 estimate = -1;
        QString root;
        QueueResourceGuard::Fit fit;
    };
    SpacePlan planSpace(const QueueEntry &entry, qint64 leaving = 0) const;

public:
    //! A "resources" block for @p entry if it does not fit now, none if it
    //! does: what "Try again" asks (review 66d.7).
    BlockReason spaceBlock(const QueueEntry &entry) const
    {
        const SpacePlan plan = planSpace(entry);
        return plan.fit.fits ? BlockReason{} : resourcesBlock(plan);
    }

private:
    SpacePlan planSpaceAt(const QueueEntry &entry,
                          qint64 estimate,
                          const QString &root,
                          qint64 leaving = 0) const;
    static BlockReason resourcesBlock(const SpacePlan &plan);
    //! Blocks for resources lifted where the preparation fits now (lot C6.8);
    //! false on a store failure.
    bool liftResourceBlocks();
    //! The block of a preparation that failed where it no longer fits: it
    //! waits for room (lot C6.8) instead of failing. None: another failure.
    std::optional<BlockReason> shortOfSpaceAfterFailure(const QueueEntry &entry);
    void recheckSpaceLater();
    int preparedCount() const;
    QList<PrepStep> stepsFor(const QueueEntry &entry) const;
    ArtifactSetRef newArtifactSet(const QueueEntry &entry, const QString &root) const;
    bool requestStop(const QueueEntry &entry, PendingStop why, Disposition disposition);
    bool isCurrent(qint64 postId, const QString &runId) const;
    bool recordStep(qint64 postId, PrepStep step, bool ok, const QString &error, qint64 bytes);
    bool holdsWhatOnlyItsRuntimeSettles(qint64 postId, const QString &runId, const QString &error);
    void holdUnprovenStop(qint64 postId,
                          const QString &runId,
                          PendingStop why,
                          const QString &reason);
    bool recordQuiesced(qint64 postId,
                        const QString &runId,
                        PendingStop why,
                        bool manifest,
                        bool wasTransfer,
                        qint64 activeMs);
    void historyHeld(qint64 postId);
    void enterTechnicalPause(const QString &reason);
    //! Applies @p write now, or after the acknowledgements already waiting;
    //! a failure keeps it waiting and pauses the queue technically.
    void applyInOrder(std::function<bool()> write);

    PostQueue *_queue;
    QueueExecutor *_executor;
    Budget _budget;
    std::function<Admission(const QueueEntry &)> _admission;
    std::function<Admission(const QueueEntry &, const QueueEntry &)> _preflight;

    QHash<qint64, QList<PrepStep>> _remainingSteps; //!< preparation slot: steps left
    QHash<qint64, qint64> _preparedBytes;           //!< bytes produced so far
    QHash<qint64, qint64> _preparationEstimates;    //!< what it writes in all, -1 unknown
    QTimer *_spaceRecheck = nullptr;                //!< space short: looked at again on its own
    bool _spaceShort = false;                       //!< this evaluation found a preparation too big
    qint64 _stepRunning = 0;                        //!< post id whose step is running
    QHash<qint64, PendingStop> _pendingStops;
    qint64 _pausedTransfer = 0;
    bool _closing = false; //!< keepRunningForClose(): nothing new starts
    bool _scheduled = false;
    PreparationFailure _preparationFailure = PreparationFailure::Block;
    //! Of posts whose tool ran out of room: what it had written, and more.
    QHash<qint64, qint64> _spaceFloors;
    bool _technicalPause = false;
    QString _technicalReason;
    QList<std::function<bool()>> _waitingWrites; //!< acknowledgements not yet durable
    //! Runs whose outcome waits for the history to hold their confirmations
    //! (lot C6.5): the technical pause stays while any does.
    QSet<qint64> _awaitingHistory;
    //! The post (and run) whose finalization goes on without a transfer slot,
    //! until its local work is handed over.
    qint64 _localFinalization = 0;
    QString _localFinalizationRun;
    //! Posts whose F2 was asked and not answered yet: nothing new starts
    //! meanwhile, a refusal of the history pauses the queue first (lot C6.5).
    QSet<qint64> _awaitingF2;
    //! Transfers whose F2 the history refused: asked again once the queue goes on.
    QHash<qint64, QString> _finalizeAgain;
    std::function<NothingLeft(const QueueEntry &)> _nothingLeft;
    //! Engaged entries found with something left, by the run and revision
    //! they were checked at: not asked again while those stay.
    QHash<qint64, QString> _somethingLeft;
    QSet<qint64> _stuck; //!< runtimes whose stop is not proven: they keep their slot
    QSet<QString> _startedRuns; //!< runs whose transfer really started
};

} // namespace queue

#endif // QUEUE_QUEUESCHEDULER_H
