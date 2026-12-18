// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// QueueScheduler on a FakeQueueExecutor: strict order, preparation and
// transfer slots, budget, the full "post now" rule, pause, stops and
// stale acknowledgements (plan_queue.md §3.4, §3.5).
//
//========================================================================

#include "QueueTestHelpers.h"
#include "queue/FakeQueueExecutor.h"
#include "queue/InMemoryQueueStore.h"
#include "queue/QueueResourceGuard.h"
#include "queue/QueueScheduler.h"

#include <QSignalSpy>
#include <QtTest>

#include <limits>
#include <memory>

using namespace queue;
using queuetest::makeOptions;
using queuetest::settle;
using Kind = FakeQueueExecutor::Command::Kind;

class tst_QueueScheduler : public QObject
{
    Q_OBJECT

private:
    struct Fixture
    {
        InMemoryQueueStore store;
        PostQueue queue{ &store, QStringLiteral("session") };
        FakeQueueExecutor executor;
        std::unique_ptr<QueueScheduler> scheduler;
        qint64 freeBytes = -1;    //!< < 0: unlimited
        bool freeUnknown = false; //!< the free space cannot be told

        explicit Fixture(int preparedMax = 2, int recheckMs = 60 * 1000)
        {
            QueueScheduler::Budget budget;
            budget.preparedMax = preparedMax;
            budget.marginBytes = 100;
            budget.freeBytes = [this](const QString &) -> qint64 {
                if (freeUnknown)
                    return -1;
                return freeBytes < 0 ? std::numeric_limits<qint64>::max() : freeBytes;
            };
            budget.recheckMs = recheckMs;
            scheduler = std::make_unique<QueueScheduler>(&queue, &executor, budget);
        }
        qint64 add(const QString &name,
                   bool compress = false,
                   bool par2 = false,
                   qint64 bytes = 1000)
        {
            return queue.submit(makeOptions(name, compress, par2, bytes), Origin::Auto)
                .postIds.value(0);
        }
        Lifecycle state(qint64 id) const { return queue.find(id)->lifecycle; }
        //! Runs every step of the preparation of @p id to success.
        void finishPreparation(qint64 id)
        {
            for (int i = 0; i < 4 && state(id) == Lifecycle::Preparing; ++i) {
                QVERIFY(executor.ackStep(id, true, 100));
                settle();
            }
        }
        //! As a restored queue leaves it: everything posted, its result
        //! written by its restoration, Finalizing with no runtime (lot C6.5).
        bool restoreFinalizing(qint64 id)
        {
            RestoreFacts facts;
            facts.runId = queue.find(id)->runId;
            facts.recipeRevision = queue.find(id)->recipeRevision;
            RestoreDecision decision;
            decision.step = RestoreStep::Finalize;
            return queue.engineRestore(id, decision, facts);
        }
        void finishTransfer(qint64 id)
        {
            QVERIFY(executor.ackTransferFinished(id));
            settle();
            QVERIFY(executor.ackFinalized(id));
            settle();
        }
    };

private slots:
    void readyHeadStartsAtOnce()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QCOMPARE(f.executor.count(Kind::Activate, a), 1);
        f.finishTransfer(a);
        QVERIFY(!f.queue.find(a)); // retired after F3
    }

    void strictOrderWaitsForTheHeadPreparation()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true, true);
        const qint64 b = f.add(QStringLiteral("b")); // ready, but behind a
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QVERIFY(f.executor.last(Kind::Prepare, a));
        QCOMPARE(f.executor.last(Kind::Prepare, a)->step, PrepStep::Compress);
        QCOMPARE(f.state(b), Lifecycle::Queued);
        QCOMPARE(f.executor.count(Kind::Activate), 0);
        QVERIFY(f.executor.ackStep(a, true, 300));
        settle();
        QVERIFY(f.executor.last(Kind::Prepare, a));
        QCOMPARE(f.executor.last(Kind::Prepare, a)->step, PrepStep::Par2);
        QVERIFY(f.executor.ackStep(a, true, 30));
        settle();
        QVERIFY(f.executor.last(Kind::Prepare, a));
        QCOMPARE(f.executor.last(Kind::Prepare, a)->step, PrepStep::Collect);
        QVERIFY(f.executor.ackStep(a));
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QCOMPARE(f.queue.find(a)->artifacts.bytes, qint64(330));
        QCOMPARE(f.queue.find(a)->artifacts.generation, 1);
        QCOMPARE(f.state(b), Lifecycle::Queued);
    }

    void pauseFallsBetweenTwoSteps()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true, true);
        settle();
        f.queue.setPaused(true);
        QVERIFY(f.executor.ackStep(a, true, 300)); // rar ends while paused
        settle();
        QCOMPARE(f.executor.count(Kind::Prepare, a), 1); // par2 does not start
        f.queue.setPaused(false);
        settle();
        QVERIFY(f.executor.last(Kind::Prepare, a));
        QCOMPARE(f.executor.last(Kind::Prepare, a)->step, PrepStep::Par2);
    }

    void pauseHoldsTheActiveTransfer()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        f.queue.setPaused(true);
        settle();
        QCOMPARE(f.executor.count(Kind::Pause, a), 1);
        f.finishTransfer(a);
        QCOMPARE(f.state(b), Lifecycle::Queued); // nothing new while paused
        f.queue.setPaused(false);
        settle();
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void nextEntryIsPreparedWhileTheActivePosts()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QCOMPARE(f.state(b), Lifecycle::Queued); // anticipation waits for the real start
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        f.finishPreparation(b);
        QCOMPARE(f.state(b), Lifecycle::Prepared);
        f.finishTransfer(a);
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void speculativePreparationRespectsTheCount()
    {
        Fixture f(0);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        QCOMPARE(f.state(b), Lifecycle::Queued); // no speculative preparation at 0
        f.finishTransfer(a);
        QCOMPARE(f.state(b), Lifecycle::Preparing); // required once it is the head
    }

    void requiredPreparationNeedsSpaceAndNeverDeletes()
    {
        Fixture f;
        f.freeBytes = 500; // 1000 bytes of sources + margin do not fit
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("resources"));
        QCOMPARE(f.executor.count(Kind::Prepare), 0);
        f.freeBytes = 1'000'000;
        f.queue.setRevalidateFunction([](const QueueEntry &) { return BlockReason{}; });
        QVERIFY(f.queue.revalidate(a, f.queue.view()).ok());
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
    }

    void overtakenPreparationFinishesAndWaits()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"), true);
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        QVERIFY(f.queue.postNext({ c }, f.queue.view()).ok()); // c overtakes b
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing); // not killed by the move
        f.finishPreparation(b);
        QCOMPARE(f.state(b), Lifecycle::Prepared);
        QCOMPARE(f.state(c), Lifecycle::Preparing); // the head's preparation is required
        f.finishTransfer(a);
        QCOMPARE(f.state(b), Lifecycle::Prepared); // ready, but behind c: it waits
        QCOMPARE(f.executor.count(Kind::Activate, b), 0);
        f.finishPreparation(c);
        QCOMPARE(f.state(c), Lifecycle::Posting);
    }

    void postNowPreparesTheTargetWhileTheActiveKeepsPosting()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"), true);
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing); // speculative
        QVERIFY(f.queue.postNow(c, f.queue.view()).ok());
        settle();
        QVERIFY(f.executor.last(Kind::Interrupt, b));
        QCOMPARE(f.executor.last(Kind::Interrupt, b)->disposition, Disposition::Keep);
        QCOMPARE(f.state(b), Lifecycle::Quiescing);
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 0); // the active keeps posting
        const QString bRun = f.queue.find(b)->runId;
        QVERIFY(f.executor.ackQuiesced(b));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Queued);
        QVERIFY(f.queue.find(b)->runId != bRun); // successor run
        QCOMPARE(f.state(c), Lifecycle::Preparing);
        f.finishPreparation(c);
        QCOMPARE(f.state(c), Lifecycle::Prepared);
        QVERIFY(f.executor.last(Kind::Interrupt, a));
        QCOMPARE(f.executor.last(Kind::Interrupt, a)->disposition, Disposition::Keep);
        QCOMPARE(f.queue.intent().state, PostNowIntent::State::Switching);
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.queue.order(), (QList<qint64>{ c, a, b }));
        QCOMPARE(f.state(c), Lifecycle::Posting);
        QVERIFY(f.queue.find(a)->transferManifestEngaged);
        QCOMPARE(f.queue.find(a)->runNo, 2);
        f.finishTransfer(c);
        QCOMPARE(f.state(a), Lifecycle::Posting); // resumes right after
    }

    void postNowOfAReadyTargetSwitchesAtOnce()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.state(a), Lifecycle::Quiescing);
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    //! The time the old active sent is kept with its interruption, in the
    //! switch's own transaction (lot C6.11).
    void aSwitchKeepsTheTimeTheOldActiveSent()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QVERIFY(f.executor.last(Kind::Interrupt, a));
        const QString oldRun = f.queue.find(a)->runId;
        QVERIFY(f.executor.ackQuiesced(a, true, true, 4200));
        settle();
        QCOMPARE(f.store.keptActiveMs(oldRun), qint64(4200));
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void postNowIsDroppedWhenTheActiveEndsFirst()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        f.finishTransfer(a); // ends naturally while b prepares
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.at(0).at(1).toString(), QStringLiteral("active_changed"));
        f.finishPreparation(b);
        QCOMPARE(f.state(b), Lifecycle::Posting); // simply next, no resurrection of a
    }

    void switchKeepsTheOldActiveWhenTheTargetFails()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.queue.intent().state, PostNowIntent::State::Switching);
        QVERIFY(
            f.queue.engineBlock(b, { QStringLiteral("sources_missing"), {} }, Lifecycle::Queued));
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QCOMPARE(f.queue.order().first(), a);
        QCOMPARE(f.state(a), Lifecycle::Posting); // repart with its successor run
        QCOMPARE(f.queue.find(a)->runNo, 2);
        QVERIFY(f.executor.last(Kind::Activate, a));
        QCOMPARE(f.executor.last(Kind::Activate, a)->runId, f.queue.find(a)->runId);
    }

    void vpnPreflightBlocksTheSwitch()
    {
        Fixture f;
        f.scheduler->setSwitchPreflight([](const QueueEntry &, const QueueEntry &) {
            return QueueScheduler::Admission::Blocked;
        });
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 0); // never interrupted for nothing
    }

    void holdingTheActiveKeepsItForLater()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QCOMPARE(f.queue.setHeld({ a }, true, f.queue.view()).status,
                 QueueCommandResult::Status::InProgress);
        settle();
        QCOMPARE(f.state(a), Lifecycle::Quiescing);
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QVERIFY(f.queue.find(a)->held);
        QVERIFY(f.queue.find(a)->transferManifestEngaged);
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void aKeepAfterTheNaturalEndIsMoot()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        const QString run = f.queue.find(a)->runId;
        // It ended on its own, its F1 waiting behind a refused write...
        f.store.failNextCommits(1);
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        // ...when a hold asks it to stop and keep.
        QCOMPARE(f.queue.setHeld({ a }, true, f.queue.view()).status,
                 QueueCommandResult::Status::InProgress);
        settle();
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        // The first durable outcome wins: F1, then its finalization; the hold
        // is moot, nothing is renewed and the queue goes on.
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(f.store.resultOf(run));
        QCOMPARE(f.queue.find(a)->runId, run);
        QCOMPARE(f.state(a), Lifecycle::Finalizing);
        QVERIFY(!f.queue.find(a)->held);
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        QVERIFY(!f.scheduler->isTechnicallyPaused());
    }

    void aKeepWrittenFirstMakesTheLateEndStale()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        const QString run = f.queue.find(a)->runId;
        QCOMPARE(f.queue.setHeld({ a }, true, f.queue.view()).status,
                 QueueCommandResult::Status::InProgress);
        settle();
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QVERIFY(f.queue.find(a)->runId != run);
        // Its old run's end, come late: nothing of it is recorded.
        emit f.executor.transferFinished(a, run, AttemptResult{});
        settle();
        QVERIFY(!f.store.resultOf(run));
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QVERIFY(f.queue.find(a)->held);
        QCOMPARE(f.executor.count(Kind::Finalize, a), 0);
    }

    void aSwitchOnAnActiveThatEndsFirstIsLetGo()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        const QString run = f.queue.find(a)->runId;
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.state(a), Lifecycle::Quiescing);
        // It ends on its own before the switch is written.
        f.store.failNextCommits(1);
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(f.store.resultOf(run));
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.at(0).at(1).toString(), QStringLiteral("active_finished"));
        QVERIFY(f.queue.intent().isNull());
        QVERIFY(!f.scheduler->isTechnicallyPaused());
    }

    void aSwitchWhoseStopWasNeverAskedIsLetGoByTheResult()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        const QString run = f.queue.find(a)->runId;
        // The switch is written, the stop of the active is refused: never asked.
        f.store.failCommitsWhere([](const QueueTransaction &tx) {
            for (const QueueEntry &e : tx.upserts)
                if (e.lifecycle == Lifecycle::Quiescing)
                    return true;
            return false;
        });
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.queue.intent().state, PostNowIntent::State::Switching);
        QCOMPARE(f.state(a), Lifecycle::Posting);
        f.store.failCommitsWhere({});
        // It ends on its own: its result lets the switch go.
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.store.resultOf(run));
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.at(0).at(1).toString(), QStringLiteral("active_finished"));
    }

    void anOutcomeWaitingForTheHistoryPausesTheQueue()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        const QString run = f.queue.find(a)->runId;
        emit f.executor.historyRefused(a, QStringLiteral("other-run"), QStringLiteral("x"));
        QVERIFY(!f.scheduler->isTechnicallyPaused()); // not its run
        emit f.executor.historyRefused(a, run, QStringLiteral("history_flush_failed"));
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kHistoryFlushPending));
        // Resumed by the user meanwhile: the pause stays while it waits.
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        // Its outcome, once the history holds it, goes on as usual, and the
        // queue with it.
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.store.resultOf(run));
        QVERIFY(!f.scheduler->isTechnicallyPaused());
    }

    void aKeepAnsweredAfterTheEndLeavesNothingBehind()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        const PersistedQueueOptions options = f.queue.find(a)->options;
        QCOMPARE(f.queue.setHeld({ a }, true, f.queue.view()).status,
                 QueueCommandResult::Status::InProgress);
        settle();
        // Its own end first: F1, then F2 and F3, and it leaves...
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
        // ...before the keep's late answer.
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        // Resumed from the history: what is asked of it is heard again.
        QVERIFY(f.queue.enqueueExisting(a, options, Origin::Resume).ok());
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        const int before = f.executor.count(Kind::Interrupt, a);
        QCOMPARE(f.queue.setHeld({ a }, true, f.queue.view()).status,
                 QueueCommandResult::Status::InProgress);
        settle();
        QCOMPARE(f.executor.count(Kind::Interrupt, a), before + 1);
    }

    void aWaitForTheHistoryNeverHidesAnotherFailure()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        QVERIFY(f.executor.ackTransferStarted(a)); // b is prepared meanwhile
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        emit f.executor.historyRefused(a, f.queue.find(a)->runId, QStringLiteral("x"));
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kHistoryFlushPending));
        // Meanwhile a preparation step is refused by the history.
        QSignalSpy changed(f.scheduler.get(), &QueueScheduler::technicalPauseChanged);
        QVERIFY(f.executor.ackStep(b, false, 0, stepError(kStepStoreFailed, QStringLiteral("x"))));
        settle();
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kStepStoreFailed));
        QCOMPARE(changed.count(), 1);
        QCOMPARE(changed.at(0).at(1).toString(), QLatin1String(kStepStoreFailed));
        // The history holds a's outcome at last: b's failure keeps the queue
        // paused until the user resumes it.
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kStepStoreFailed));
        QCOMPARE(f.executor.count(Kind::Prepare, b), 1); // b not started again on its own
    }

    void aFinalizationLeftWithoutItsRuntimeIsRepairedLocally()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        // Both left Finalizing by their restoration, no runtime, no slot.
        QVERIFY(f.restoreFinalizing(a));
        QVERIFY(f.restoreFinalizing(b));
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 0); // never while paused
        f.queue.setPaused(false);
        settle();
        // One at a time, with no transfer slot.
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        QCOMPARE(f.executor.count(Kind::Finalize, b), 0);
        QVERIFY(f.scheduler->hasLocalFinalization());
        QVERIFY(!f.queue.activeEntry());
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.executor.count(Kind::CompleteLocalWork, a), 1);
        // Its local work handed over: the next one.
        QCOMPARE(f.executor.count(Kind::Finalize, b), 1);
    }

    void aLocalFinalizationTheHistoryRefusesIsAskedAgain()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QVERIFY(f.restoreFinalizing(a));
        f.queue.setPaused(false);
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        // Not published: the history could not be read.
        QVERIFY(
            f.executor.ackFinalized(a, false, stepError(kStepStoreFailed, QStringLiteral("x"))));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QVERIFY(!f.queue.find(a)->blocked.isBlocked()); // nothing wrong with the post
        QVERIFY(!f.scheduler->hasLocalFinalization());
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
        // Failing for itself: blocked, to retry or abandon.
        QVERIFY(f.executor.ackFinalized(a, false, QStringLiteral("destination taken")));
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("finalization_failed"));
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
    }

    void aLocalFinalizationIsAnsweredBeforeAnythingElseStarts()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.restoreFinalizing(a));
        f.queue.setPaused(false);
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        // Its answer not in yet: nothing starts beside it.
        QCOMPARE(f.executor.count(Kind::Activate, b), 0);
        // The history refused it: the queue waits, b never started meanwhile.
        QVERIFY(
            f.executor.ackFinalized(a, false, stepError(kStepStoreFailed, QStringLiteral("x"))));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.executor.count(Kind::Activate, b), 0);
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
        QCOMPARE(f.executor.count(Kind::Activate, b), 0);
        // Answered, and done: b goes.
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.executor.count(Kind::Activate, b), 1);
    }

    void anEngagedEntryWithNothingLeftIsFinalizedNeverActivated()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        // a kept after a transfer that engaged its manifest and sent it all.
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineKeepForRestart(a, f.queue.find(a)->runId, 0, true, false, true));
        QVERIFY(f.queue.find(a)->transferManifestEngaged);
        f.scheduler->setNothingLeftCheck([&f](const QueueEntry &entry) {
            return f.restoreFinalizing(entry.postId) ? NothingLeft::Finalizing
                                                     : NothingLeft::StoreFailed;
        });
        f.queue.setPaused(false);
        settle();
        // Finalized locally, never activated; nothing else starts meanwhile.
        QCOMPARE(f.executor.count(Kind::Activate, a), 0);
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        QCOMPARE(f.state(a), Lifecycle::Finalizing);
        QCOMPARE(f.executor.count(Kind::Activate, b), 0);
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.executor.count(Kind::Activate, b), 1);
    }

    //! "Post now" towards a kept entry with nothing left to send, asked while
    //! paused: at resume, it is finalized beside the transfer, never by
    //! interrupting it; the intent goes (lot C6.5d).
    void aPostNowTargetWithNothingLeftNeverInterruptsTheActive()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.queue.engineActivate(b));
        QVERIFY(f.queue.engineKeepForRestart(b, f.queue.find(b)->runId, 0, true, false, true));
        QVERIFY(f.queue.engineActivate(a));
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        f.scheduler->setNothingLeftCheck([&f](const QueueEntry &entry) {
            return f.restoreFinalizing(entry.postId) ? NothingLeft::Finalizing
                                                     : NothingLeft::StoreFailed;
        });
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        f.queue.setPaused(false);
        settle();
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.at(0).at(1).toString(), QStringLiteral("nothing_left"));
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 0);
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QCOMPARE(f.executor.count(Kind::Finalize, b), 1);
        QCOMPARE(f.executor.count(Kind::Activate, b), 0);
    }

    void anEngagedEntryTheHistoryCannotTellIsNeverActivated()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineKeepForRestart(a, f.queue.find(a)->runId, 0, true, false, true));
        int asked = 0;
        NothingLeft answer = NothingLeft::StoreFailed;
        f.scheduler->setNothingLeftCheck([&asked, &answer](const QueueEntry &) {
            ++asked;
            return answer;
        });
        f.queue.setPaused(false);
        settle();
        // Unreadable: the queue waits, nothing is activated.
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.executor.count(Kind::Activate, a), 0);
        // Something left to send: the transfer goes on as ever, never asked
        // again while its run and recipe stay.
        answer = NothingLeft::SomethingLeft;
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Activate, a), 1);
        const int afterActivation = asked;
        f.scheduler->reevaluate();
        settle();
        QCOMPARE(asked, afterActivation);
    }

    void cancelAllAbandonsAFinalizationWaitingToStart()
    {
        Fixture f;
        f.queue.setPaused(true);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.restoreFinalizing(a));
        QVERIFY(f.restoreFinalizing(b));
        QVERIFY(f.queue.engineBlock(b,
                                    { QStringLiteral("finalization_failed"), {} },
                                    Lifecycle::Finalizing));
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 0); // paused: never started
        // Cancel all: what waits to start is abandoned, facts kept (lot C6.5).
        QVERIFY(f.scheduler->abandonWaitingFinalizations());
        settle();
        QVERIFY(!f.queue.find(a));
        QVERIFY(!f.queue.find(b));
        QCOMPARE(f.executor.count(Kind::Abandon, a), 1);
        QCOMPARE(f.executor.count(Kind::Abandon, b), 1);
        QCOMPARE(f.executor.count(Kind::Finalize, a), 0);
    }

    void aTransfersF2TheHistoryRefusesIsAskedAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        QVERIFY(
            f.executor.ackFinalized(a, false, stepError(kStepStoreFailed, QStringLiteral("x"))));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QVERIFY(!f.queue.find(a)->blocked.isBlocked());
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1); // nothing while it waits
        // A post to prepare meanwhile: it waits for each answer of a's F2.
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
        QCOMPARE(f.executor.count(Kind::Prepare, b), 0);
        QVERIFY(
            f.executor.ackFinalized(a, false, stepError(kStepStoreFailed, QStringLiteral("y"))));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.executor.count(Kind::Prepare, b), 0);
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 3);
        QCOMPARE(f.executor.count(Kind::Prepare, b), 0);
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
        QVERIFY(f.executor.count(Kind::Prepare, b) >= 1);
    }

    void aRetriedOrStaleLocalFinalizationKeepsItsGuards()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.executor.ackFinalized(a, false, QStringLiteral("disk full")));
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("finalization_failed"));
        // Retried while the queue is paused: it waits, as any local finalization.
        f.queue.setPaused(true);
        QVERIFY(f.queue.retryFinalization(a, f.queue.view()).ok());
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        f.queue.setPaused(false);
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
        QVERIFY(f.scheduler->hasLocalFinalization());
        // Its entry gone meanwhile: the answer is moot, no F3 for it, its
        // runtime just goes and nothing waits for it any more.
        QVERIFY(f.queue.engineFinishFinalization(a,
                                                 f.queue.find(a)->runId,
                                                 FinalizationStep::Kind::Abandon));
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QCOMPARE(f.executor.count(Kind::Abandon, a), 1);
        QCOMPARE(f.executor.count(Kind::CompleteLocalWork, a), 0);
        QVERIFY(!f.scheduler->hasLocalFinalization());
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void aCloseKeepsTheTransferAndThePreparation()
    {
        Fixture f(0);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"));
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok()); // b must be prepared first
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        f.scheduler->keepRunningForClose();
        QCOMPARE(dropped.count(), 1);
        QCOMPARE(dropped.at(0).at(1).toString(), QStringLiteral("closing"));
        QCOMPARE(f.executor.last(Kind::Interrupt, a)->disposition, Disposition::Keep);
        QCOMPARE(f.executor.last(Kind::Interrupt, b)->disposition, Disposition::Keep);
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        QVERIFY(f.executor.ackQuiesced(b));
        settle();
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QVERIFY(f.queue.find(a)->transferManifestEngaged);
        QVERIFY(!f.queue.find(a)->held); // kept, not suspended
        QCOMPARE(f.queue.find(a)->runNo, 2);
        QCOMPARE(f.state(b), Lifecycle::Queued);
        QCOMPARE(f.state(c), Lifecycle::Queued);
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b, c }));
        QCOMPARE(f.executor.count(Kind::Activate, a), 1); // nothing started again
        QCOMPARE(f.executor.count(Kind::Activate, c), 0);
    }

    void aCloseCanLetTheTransferEnd()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing); // speculative
        f.scheduler->keepRunningForClose(true);
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 0);
        QCOMPARE(f.executor.count(Kind::Pause, a), 0); // not held either
        QVERIFY(f.executor.ackQuiesced(b));
        settle();
        f.finishTransfer(a);
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.state(b), Lifecycle::Queued); // nothing starts after it
    }

    void aCloseLetsASwitchUnderWayEnd()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.queue.intent().state, PostNowIntent::State::Switching);
        f.scheduler->keepRunningForClose();
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 1); // asked once, by the switch
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QVERIFY(f.queue.intent().isNull());
        QVERIFY(!f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
        QCOMPARE(f.state(b), Lifecycle::Queued); // nothing starts while closing
        f.scheduler->cancelClose();              // the close failed elsewhere
        settle();
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void aCloseStopsNothingWhileAWriteWaits()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        f.store.failNextCommits(2); // F1, then its retry
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.scheduler->retryAfterTechnicalPause();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.state(a), Lifecycle::Posting); // F1 not written yet
        f.scheduler->keepRunningForClose();
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 0); // its runtime already finalizes
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.state(a), Lifecycle::Finalizing);
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
    }

    void aCloseAsksAStalledSwitchAgainAsASwitch()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        // The switch is written, its stop is not.
        f.store.failCommitsWhere([a](const QueueTransaction &tx) {
            for (const QueueEntry &entry : tx.upserts)
                if (entry.postId == a && entry.lifecycle == Lifecycle::Quiescing)
                    return true;
            return false;
        });
        QVERIFY(f.queue.postNow(b, f.queue.view()).ok());
        settle();
        QCOMPARE(f.queue.intent().state, PostNowIntent::State::Switching);
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.store.failCommitsWhere({});
        f.scheduler->retryAfterTechnicalPause();
        f.scheduler->keepRunningForClose();
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 1);
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QVERIFY(f.queue.intent().isNull()); // committed as a switch
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
        QCOMPARE(f.state(b), Lifecycle::Queued);
    }

    void aCloseFromTheAdmissionStartsNoPreparation()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        // A VPN refused while the head is admitted: its handler closes the queue.
        f.scheduler->setAdmission([&f, a](const QueueEntry &entry) {
            if (entry.postId != a)
                return QueueScheduler::Admission::Proceed;
            f.scheduler->keepRunningForClose();
            return QueueScheduler::Admission::Blocked;
        });
        settle();
        QVERIFY(f.queue.find(a)->blocked.isBlocked());
        QCOMPARE(f.state(b), Lifecycle::Queued);
        QCOMPARE(f.executor.count(Kind::Prepare, b), 0);
        QCOMPARE(f.executor.count(Kind::Activate, a), 0);
    }

    void removingTheActiveIsATerminalStop()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok());
        settle();
        QVERIFY(f.executor.last(Kind::Interrupt, a));
        QCOMPARE(f.executor.last(Kind::Interrupt, a)->disposition, Disposition::Stop);
        f.finishTransfer(a);
        QVERIFY(!f.queue.find(a));
    }

    void cancellingAPreparationRetiresTheEntry()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok());
        settle();
        QVERIFY(f.executor.ackStep(a)); // a step that was running ends meanwhile: ignored
        QVERIFY(f.executor.ackQuiesced(a));
        settle();
        QVERIFY(!f.queue.find(a));
    }

    void finalizationFailureBlocksUntilRetried()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.executor.ackFinalized(a, false, QStringLiteral("disk full")));
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("finalization_failed"));
        QCOMPARE(f.state(b), Lifecycle::Posting); // the blocked finalization frees the slot
        QVERIFY(f.queue.retryFinalization(a, f.queue.view()).ok());
        settle();
        // Unblocked, it holds no slot: F2 asked again as a local finalization.
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
    }

    void unprovenStopBlocksWithoutCleanup()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const qint64 b = f.add(QStringLiteral("b"), true); // needs the slot a holds
        settle();
        QVERIFY(f.queue.setHeld({ a }, true, f.queue.view()).ok());
        settle();
        QVERIFY(f.executor.ackQuiesced(a, false));
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("quiesce_failed"));
        QCOMPARE(f.state(a), Lifecycle::Quiescing);
        QCOMPARE(f.queue.find(a)->slot, Slot::Preparation); // the runtime keeps it
        QVERIFY(!f.queue.find(a)->artifacts.isNull());      // nothing released
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused()); // the stop is still not proven
        QCOMPARE(f.executor.count(Kind::Prepare, b), 0);

        QVERIFY(f.executor.ackQuiesced(a, true)); // proven at last
        settle();
        QVERIFY(!f.scheduler->isTechnicallyPaused());
        QVERIFY(!f.queue.find(a)->blocked.isBlocked());
        QVERIFY(f.queue.find(a)->held);
        QCOMPARE(f.state(b), Lifecycle::Preparing);
    }

    void retirePolicyEndsAFailedPreparation()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        const qint64 b = f.add(QStringLiteral("b"));
        settle();
        QVERIFY(f.executor.ackStep(a, false, 0, QStringLiteral("rar exit 2")));
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.store.outcomeOf(a).result, QStringLiteral("failed"));
        QCOMPARE(f.store.outcomeOf(a).endCause, QStringLiteral("technical"));
        QVERIFY(f.store.outcomeOf(a).diagnosticJson.contains(QStringLiteral("rar exit 2")));
        QCOMPARE(f.state(b), Lifecycle::Posting); // the next one goes on
    }

    void retireThatCannotBeWrittenPauses()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        f.store.failNextCommits(1);
        QVERIFY(f.executor.ackStep(a, false));
        settle();
        QVERIFY(f.queue.find(a)); // nothing half done
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.store.outcomeOf(a).result, QStringLiteral("failed"));
    }

    void retirePolicyKeepsWhatOnlyItsRuntimeCanSettle()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        f.executor.setUnsettled(a); // sources still renamed
        QVERIFY(f.executor.ackStep(a, false));
        settle();
        // Whatever failed, its runtime still holds the way back (lot C5.7):
        // kept with its slot and set, like a stop not proven.
        QVERIFY(f.queue.find(a));
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("sources_pending_recovery"));
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QCOMPARE(f.queue.find(a)->slot, Slot::Preparation);
        QVERIFY(!f.queue.find(a)->artifacts.isNull());
        QVERIFY(f.scheduler->isTechnicallyPaused());
    }

    void aToolEndedUnprovenKeepsItsSlotAndPausesTheQueue()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        const qint64 b = f.add(QStringLiteral("b"), true); // needs the slot a holds
        settle();
        const QString run = f.queue.find(a)->runId;
        QVERIFY(
            f.executor.ackStep(a, false, 0, stepError(kStepToolUnproven, QStringLiteral("rar"))));
        settle();
        // Not retired, not blocked as a failure: the tool may still write.
        QVERIFY(f.queue.find(a));
        QCOMPARE(f.queue.find(a)->blocked.code, QLatin1String(kStepToolUnproven));
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QCOMPARE(f.queue.find(a)->slot, Slot::Preparation);
        QCOMPARE(f.queue.find(a)->runId, run);
        QVERIFY(!f.queue.find(a)->artifacts.isNull());
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kStepToolUnproven));
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused()); // nothing proves it stopped since
        QCOMPARE(f.executor.count(Kind::Prepare, b), 0);
        QCOMPARE(f.executor.count(Kind::Prepare, a), 1); // no next step either
    }

    void aRefusedSupervisionKeepsThePostForANewAttempt()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        const QString run = f.queue.find(a)->runId;
        QVERIFY(f.executor.ackStep(a, false, 0, stepError(kStepStoreFailed, QStringLiteral("db"))));
        settle();
        // The history refused, not the post: kept, unblocked, under a new run.
        QVERIFY(f.queue.find(a));
        QVERIFY(!f.queue.find(a)->blocked.isBlocked());
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QVERIFY(f.queue.find(a)->runId != run);
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kStepStoreFailed));
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(!f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.state(a), Lifecycle::Preparing); // prepared again
        QCOMPARE(f.executor.count(Kind::Prepare, a), 2);
    }

    void aRefusedSupervisionWithWorkStillHeldRenewsNothing()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        const QString run = f.queue.find(a)->runId;
        f.executor.setUnsettled(a); // sources its runtime could not rename back
        QVERIFY(f.executor.ackStep(a, false, 0, stepError(kStepStoreFailed, QStringLiteral("db"))));
        settle();
        // A new run would be refused by the runtime still there: none starts.
        QCOMPARE(f.queue.find(a)->runId, run);
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QCOMPARE(f.queue.find(a)->slot, Slot::Preparation);
        QCOMPARE(f.queue.find(a)->blocked.code, QLatin1String(kStepStoreFailed));
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.executor.count(Kind::Prepare, a), 1);
    }

    void anActivationTheHistoryCouldNotReadRecordsNoResult()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        const QString run = f.queue.find(a)->runId;
        AttemptResult attempt;
        attempt.result = QStringLiteral("failed");
        attempt.endCause = QStringLiteral("technical");
        attempt.transferred = false;
        attempt.storeFailed = true; // its manifest could not be read (lot C5.8)
        emit f.executor.transferFinished(a, run, attempt);
        settle();
        // No result recorded: kept for a new attempt, the queue waits.
        QVERIFY(!f.store.resultOf(run));
        QVERIFY(f.queue.find(a));
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QVERIFY(f.queue.find(a)->runId != run);
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.scheduler->technicalPauseReason(), QLatin1String(kStepStoreFailed));
    }

    void aPreparedSetIsKeptWhenItsActivationCannotBeRead()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        QVERIFY(f.executor.ackStep(a, true, 300)); // compression
        settle();
        QVERIFY(f.executor.ackStep(a, true, 30)); // collection
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        const QString set = f.queue.find(a)->artifacts.id;
        QVERIFY(!set.isEmpty());
        AttemptResult attempt;
        attempt.result = QStringLiteral("failed");
        attempt.transferred = false;
        attempt.storeFailed = true;
        emit f.executor.transferFinished(a, f.queue.find(a)->runId, attempt);
        settle();
        // The same set is checked again by the next attempt (lot C5.8): back
        // to Prepared, never prepared anew.
        QCOMPARE(f.state(a), Lifecycle::Prepared);
        QCOMPARE(f.queue.find(a)->artifacts.id, set);
        QVERIFY(f.scheduler->isTechnicallyPaused());
        const int prepares = f.executor.count(Kind::Prepare, a);
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Prepare, a), prepares);
        QCOMPARE(f.executor.count(Kind::Activate, a), 2);
        QCOMPARE(f.executor.last(Kind::Activate, a)->setId, set);
        QCOMPARE(f.state(a), Lifecycle::Posting);
    }

    void finalizationFollowsF1ThenF3()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        const QString run = f.queue.find(a)->runId;
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        // F1 recorded with Finalizing, then only F2 is asked.
        QCOMPARE(f.state(a), Lifecycle::Finalizing);
        QVERIFY(f.store.resultOf(run));
        QCOMPARE(f.store.resultOf(run)->result, QStringLiteral("success"));
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1);
        QCOMPARE(f.executor.count(Kind::CompleteLocalWork, a), 0);
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        // F3, then the local work: never before the entry left durably.
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.store.finalizationOf(run), FinalizationStep::Kind::Complete);
        QCOMPARE(f.executor.count(Kind::CompleteLocalWork, a), 1);
    }

    void aFailedF1AsksForNoF2()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        f.store.failNextCommits(1);
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 0);
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.executor.count(Kind::Finalize, a), 1); // asked once F1 holds
    }

    void aFailedF2BlocksThenRetryCompletes()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QVERIFY(f.executor.ackTransferFinished(a));
        settle();
        QVERIFY(f.executor.ackFinalized(a, false, QStringLiteral("disk full")));
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("finalization_failed"));
        QCOMPARE(f.executor.count(Kind::CompleteLocalWork, a), 0);
        QVERIFY(f.queue.retryFinalization(a, f.queue.view()).ok());
        settle();
        // Asked once again, never twice.
        QCOMPARE(f.executor.count(Kind::Finalize, a), 2);
        QCOMPARE(f.executor.count(Kind::RetryFinalization, a), 0);
        QVERIFY(f.executor.ackFinalized(a));
        settle();
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.executor.count(Kind::CompleteLocalWork, a), 1);
    }

    void failedWriteHoldsTheQueueUntilRetried()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QSignalSpy pauses(f.scheduler.get(), &QueueScheduler::technicalPauseChanged);
        settle();
        QVERIFY(f.executor.ackStep(a, true, 300)); // compression
        settle();
        f.store.failNextCommits(1);
        QVERIFY(f.executor.ackStep(a, true, 10)); // collection: "prepared" is not written
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(pauses.size(), 1);
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QCOMPARE(f.executor.count(Kind::Activate), 0);
        f.scheduler->reevaluate();
        QCOMPARE(f.executor.count(Kind::Activate), 0); // nothing starts meanwhile

        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(!f.scheduler->isTechnicallyPaused());
        QCOMPARE(pauses.size(), 2);
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QCOMPARE(f.queue.find(a)->artifacts.bytes, qint64(310)); // recorded once
    }

    void acknowledgementsWaitBehindAFailedOne()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        f.store.failNextCommits(1);
        QVERIFY(f.executor.ackTransferFinished(a)); // "finalizing" is not written
        settle();
        QVERIFY(f.executor.ackFinalized(a)); // must not retire before it
        settle();
        QVERIFY(f.queue.find(a));
        QCOMPARE(f.state(a), Lifecycle::Posting);
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(!f.queue.find(a)); // both applied, in order
        QVERIFY(!f.scheduler->isTechnicallyPaused());
    }

    void stopIsAskedOnlyOnceQuiescingIsWritten()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QCOMPARE(f.state(a), Lifecycle::Posting);
        f.store.failNextCommits(1);
        QVERIFY(f.queue.remove({ a }, RemovePolicy::Default, f.queue.view()).ok());
        settle();
        QCOMPARE(f.executor.count(Kind::Interrupt, a), 0);
        QCOMPARE(f.state(a), Lifecycle::Posting);
        QVERIFY(f.scheduler->isTechnicallyPaused());
    }

    void failedActivationStartsNoTransfer()
    {
        Fixture f;
        f.store.failNextCommits(1);
        const qint64 a = f.add(QStringLiteral("a")); // admission itself fails
        QCOMPARE(a, qint64(0));
        const qint64 b = f.add(QStringLiteral("b"));
        f.store.failNextCommits(1); // the activation of b
        settle();
        QCOMPARE(f.executor.count(Kind::Activate), 0);
        QCOMPARE(f.state(b), Lifecycle::Queued);
        QVERIFY(f.scheduler->isTechnicallyPaused());
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QCOMPARE(f.state(b), Lifecycle::Posting);
    }

    void vpnAdmissionWaitsOrBlocks()
    {
        Fixture f;
        QueueScheduler::Admission answer = QueueScheduler::Admission::Wait;
        f.scheduler->setAdmission([&answer](const QueueEntry &) { return answer; });
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        QCOMPARE(f.state(a), Lifecycle::Queued);
        answer = QueueScheduler::Admission::Blocked;
        f.scheduler->reevaluate();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("vpn_unavailable"));
    }

    void staleAcknowledgementsAreIgnored()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        settle();
        const QString oldRun = f.queue.find(a)->runId;
        QVERIFY(f.queue.setHeld({ a }, true, f.queue.view()).ok());
        settle();
        QVERIFY(f.executor.ackQuiesced(a, true, true));
        settle();
        QVERIFY(f.queue.find(a)->runId != oldRun);
        AttemptResult late;
        late.result = QStringLiteral("success");
        emit f.executor.transferFinished(a, oldRun, late); // late, from the old run
        emit f.executor.finalized(a, oldRun, true, {});
        settle();
        QVERIFY(f.queue.find(a));
        QCOMPARE(f.state(a), Lifecycle::Queued);
    }

    //! The user's pause and a technical pause are two causes: ending one never
    //! ends the other (lot C6.9).
    void theUserPauseAndATechnicalPauseNeverEndEachOther()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        QVERIFY(f.executor.ackStep(a, true, 100)); // compressed
        settle();
        f.store.failNextCommits(1); // its preparation done, but not recorded
        QVERIFY(f.executor.ackStep(a, true, 0));
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        // The user pauses and resumes: the write still waits, nothing starts.
        f.queue.setPaused(true);
        f.queue.setPaused(false);
        settle();
        QVERIFY(f.scheduler->isTechnicallyPaused());
        QCOMPARE(f.executor.count(Kind::Activate, a), 0);
        // The write goes through while the user pauses: the user's pause stays.
        f.queue.setPaused(true);
        f.scheduler->retryAfterTechnicalPause();
        settle();
        QVERIFY(!f.scheduler->isTechnicallyPaused());
        QVERIFY(f.queue.isPaused());
        QCOMPARE(f.state(a), Lifecycle::Prepared);
        QCOMPARE(f.executor.count(Kind::Activate, a), 0);
        f.queue.setPaused(false);
        settle();
        QCOMPARE(f.executor.count(Kind::Activate, a), 1);
    }

    // --- the temporary space (lot C6.8) ------------------------------------------------------

    //! The required one ignores the count of posts prepared ahead, never the
    //! room; anticipation stops at QUEUE_PREPARED_MAX, 0, 1 or 2.
    void anticipationStopsAtTheCountOfPreparedPosts()
    {
        for (int cap : { 0, 1, 2 }) {
            Fixture f(cap);
            const qint64 a = f.add(QStringLiteral("a"));
            const QList<qint64> next{ f.add(QStringLiteral("b"), true),
                                      f.add(QStringLiteral("c"), true),
                                      f.add(QStringLiteral("d"), true) };
            settle();
            QVERIFY(f.executor.ackTransferStarted(a));
            settle();
            for (qint64 id : next)
                f.finishPreparation(id);
            int prepared = 0;
            for (qint64 id : next)
                prepared += f.state(id) == Lifecycle::Prepared ? 1 : 0;
            QCOMPARE(prepared, cap);
            QCOMPARE(f.state(next.at(cap)), Lifecycle::Queued); // waits, not blocked
            QVERIFY(!f.queue.find(next.at(cap))->blocked.isBlocked());
        }
    }

    //! A head short of room waits, blocked "resources" with what it needs and
    //! what is free, nothing deleted; room come back with no event of the
    //! queue, it goes on by itself.
    void aHeadShortOfRoomGoesOnByItselfOnceThereIsRoom()
    {
        Fixture f(2, 20);
        f.freeBytes = 50'000;
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        const BlockReason blocked = f.queue.find(a)->blocked;
        QCOMPARE(blocked.code, QStringLiteral("resources"));
        QCOMPARE(blocked.params.value(QStringLiteral("required")).toLongLong(),
                 1000 + QueueResourceGuard::kPerFileOverhead + 100);
        QCOMPARE(blocked.params.value(QStringLiteral("free")).toLongLong(), qint64(50'000));
        QCOMPARE(f.executor.count(Kind::Prepare), 0);
        QCOMPARE(f.executor.count(Kind::Interrupt), 0);
        f.freeBytes = 1'000'000; // freed by someone else: no event of the queue
        QTRY_COMPARE(f.state(a), Lifecycle::Preparing);
        QVERIFY(!f.queue.find(a)->blocked.isBlocked());
    }

    //! A room that cannot be told fits nothing: the head waits for it.
    void aRoomThatCannotBeToldStartsNothing()
    {
        Fixture f;
        f.freeUnknown = true;
        const qint64 a = f.add(QStringLiteral("a"), false, true);
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("resources"));
        QCOMPARE(f.queue.find(a)->blocked.params.value(QStringLiteral("free")).toLongLong(),
                 qint64(-1));
        QCOMPARE(f.executor.count(Kind::Prepare), 0);
        f.freeUnknown = false;
        f.scheduler->reevaluate();
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
    }

    //! Anticipation short of room just waits, never blocked: it is only ahead.
    void anticipationShortOfRoomJustWaits()
    {
        Fixture f(2, 20);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        f.freeBytes = 1000;
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Queued);
        QVERIFY(!f.queue.find(b)->blocked.isBlocked());
        f.freeBytes = -1;
        QTRY_COMPARE(f.state(b), Lifecycle::Preparing);
    }

    //! "Post now": the preparation under way gives way only to a target that
    //! fits once it stopped.
    void aTargetTooBigNeverInterruptsAPreparation()
    {
        Fixture f(2, 20);
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"), true, false, 5'000'000);
        settle();
        QVERIFY(f.executor.ackTransferStarted(a));
        settle();
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        f.freeBytes = 1'000'000; // c's archives would not fit
        QVERIFY(f.queue.postNow(c, f.queue.view()).ok());
        settle();
        QCOMPARE(f.executor.count(Kind::Interrupt, b), 0);
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        // What b has still to write is no reason to keep c out: b stops, once
        // room is back, with no event of the queue (review 66b.5).
        f.freeBytes = 5'100'000;
        QTRY_VERIFY(f.executor.last(Kind::Interrupt, b));
    }

    //! A tool that failed where the post no longer fits: it waits for room,
    //! and goes on once there is; any other failure stays a failure.
    void aToolFailureWaitsForRoomOnlyWhenThePostNoLongerFits()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        f.freeBytes = 2000; // filled by someone else meanwhile
        QVERIFY(f.executor.ackStep(a, false, 0, QStringLiteral("rar: disk full")));
        settle();
        QVERIFY(f.queue.find(a)); // not failed
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("resources"));
        f.freeBytes = -1;
        f.scheduler->reevaluate();
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        // Room enough, the tool failed all the same: no wait, a failure.
        QVERIFY(f.executor.ackStep(a, false, 0, QStringLiteral("rar: bad switch")));
        settle();
        QVERIFY(!f.queue.find(a));
    }

    //! Kept blocked when its preparation fails (with a window): a missing
    //! tool said as such, any other failure as a failed preparation; tried
    //! again from there (lot F5, review 66b.3).
    void aFailedPreparationStaysBlockedForATryAgain()
    {
        Fixture f;
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Block);
        const qint64 a = f.add(QStringLiteral("a"), true);
        const qint64 b = f.add(QStringLiteral("b"), true);
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QVERIFY(f.executor.ackStep(a,
                                   false,
                                   0,
                                   stepError(kStepToolMissing, QStringLiteral("archiver"))));
        settle();
        QVERIFY(f.queue.find(a));
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("tool_missing"));
        // The queue goes on with the next one.
        QCOMPARE(f.state(b), Lifecycle::Preparing);
        QVERIFY(f.executor.ackStep(b, false, 0, QStringLiteral("rar: bad switch")));
        settle();
        QCOMPARE(f.queue.find(b)->blocked.code, QStringLiteral("preparation_failed"));
        // Tried again: prepared anew.
        QVERIFY(f.queue.revalidate(a, f.queue.view()).ok());
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
    }

    //! A recipe that lost archiver arguments it could not keep is never
    //! archived with the defaults, whatever brought it (a duplicate): blocked
    //! for them to be entered again (review 69.1).
    void aRecipeWithoutItsArchiverArgumentsIsNeverArchived()
    {
        Fixture f;
        PersistedQueueOptions options = queuetest::makeOptions(QStringLiteral("lost"), true);
        options.omittedFields = { QStringLiteral("rarArgs") };
        const qint64 a = f.queue.submit(options, Origin::Quick).postIds.value(0);
        settle();
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("options_reentry"));
        QCOMPARE(f.executor.count(Kind::Prepare), 0);
    }

    //! Out of room again and again: it waits each time for twice the room,
    //! never the same attempt over and over (review 69.3).
    void aToolOutOfRoomAgainWaitsForTwiceTheRoom()
    {
        Fixture f(2, 20);
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        f.freeBytes = 100'000'000;
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        QVERIFY(
            f.executor.ackStep(a, false, 0, stepError(kStepOutOfSpace, QStringLiteral("5000000"))));
        QTRY_COMPARE(f.state(a), Lifecycle::Preparing); // room for more than it wrote
        f.freeBytes = 8'000'000; // more than its first wait, less than twice it
        QVERIFY(
            f.executor.ackStep(a, false, 0, stepError(kStepOutOfSpace, QStringLiteral("5000000"))));
        settle();
        QTest::qWait(100);
        QCOMPARE(f.state(a), Lifecycle::Queued);
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("resources"));
        f.freeBytes = 100'000'000;
        QTRY_COMPARE(f.state(a), Lifecycle::Preparing);
    }

    //! A tool that ran out of room, seen before its partial files went: the
    //! post waits for more room than it wrote, even once the cleanup freed
    //! what it had, and goes on by itself once there is (review 66b.1).
    void aToolOutOfRoomWaitsForMoreThanItWrote()
    {
        Fixture f(2, 20);
        f.scheduler->setPreparationFailurePolicy(QueueScheduler::PreparationFailure::Retire);
        const qint64 a = f.add(QStringLiteral("a"), true);
        settle();
        QCOMPARE(f.state(a), Lifecycle::Preparing);
        f.freeBytes = 1'500'000; // its partial files gone: the estimate fits again
        QVERIFY(
            f.executor.ackStep(a, false, 0, stepError(kStepOutOfSpace, QStringLiteral("2000000"))));
        settle();
        QVERIFY(f.queue.find(a)); // never failed, never retried at once
        QCOMPARE(f.state(a), Lifecycle::Queued);
        const BlockReason blocked = f.queue.find(a)->blocked;
        QCOMPARE(blocked.code, QStringLiteral("resources"));
        QVERIFY(blocked.params.value(QStringLiteral("required")).toLongLong() > 2'000'000);
        QTest::qWait(100);
        QCOMPARE(f.state(a), Lifecycle::Queued);
        f.freeBytes = 10'000'000; // room enough for more than it wrote
        QTRY_COMPARE(f.state(a), Lifecycle::Preparing);
        // Prepared, what it needed is known: no floor left behind.
        QVERIFY(f.executor.ackStep(a, true, 1000));
        settle();
        QVERIFY(f.state(a) != Lifecycle::Queued || !f.queue.find(a)->blocked.isBlocked());
    }

    // --- QueueResourceGuard (lot C6.7) -----------------------------------------------------

    //! What a preparation writes: archives about the size of their sources,
    //! PAR2 a percentage of what it protects, a margin per file; a source that
    //! grew takes the higher size; unknown, nothing is told; never an overflow.
    void aPreparationIsEstimatedFromItsSourcesArchivesAndPar2()
    {
        QueueEntry entry;
        entry.sourceBytes = 1000;
        entry.options.sources = { PersistedSource{} };
        entry.options.job.doCompress = true;
        entry.options.job.doPar2 = true;
        entry.options.job.par2Pct = 10;
        const qint64 per = QueueResourceGuard::kPerFileOverhead;
        QCOMPARE(QueueResourceGuard::estimate(entry), 1000 + 100 + per);
        QCOMPARE(QueueResourceGuard::estimate(entry, 2000), 2000 + 200 + per); // it grew
        QCOMPARE(QueueResourceGuard::estimate(entry, 500), 1000 + 100 + per);  // the higher
        entry.options.job.doCompress = false;                                  // PAR2 alone
        QCOMPARE(QueueResourceGuard::estimate(entry), 100 + per);
        entry.options.job.doPar2 = false; // nothing written beside the sources
        QCOMPARE(QueueResourceGuard::estimate(entry), 0);
        entry.options.job.doCompress = true;
        entry.sourceBytes = 0;
        QCOMPARE(QueueResourceGuard::estimate(entry), -1);     // cannot be told
        QCOMPARE(QueueResourceGuard::estimate(entry, 0), per); // measured: nothing there
        // Saturated, never negative.
        entry.sourceBytes = std::numeric_limits<qint64>::max() / 2 + 1;
        entry.options.job.doPar2 = true;
        entry.options.job.par2Pct = 200;
        QCOMPARE(QueueResourceGuard::estimate(entry), std::numeric_limits<qint64>::max());
        QCOMPARE(QueueResourceGuard::saturatedPercent(std::numeric_limits<qint64>::max(), 150),
                 std::numeric_limits<qint64>::max());
        QCOMPARE(QueueResourceGuard::saturatedPercent(199, 50), qint64(99));
        // Exact over the whole range: no product overflows (review 66b.8).
        QCOMPARE(QueueResourceGuard::saturatedPercent(99, std::numeric_limits<qint64>::max()),
                 std::numeric_limits<qint64>::max() / 100 * 99
                     + 99 * (std::numeric_limits<qint64>::max() % 100) / 100);
        QCOMPARE(QueueResourceGuard::saturatedPercent(50, 250), qint64(125));
    }

    //! A file system in memory takes no more than the RAM left: MemAvailable,
    //! bounded by each capped cgroup level; unknown, it fits nothing (66b.4).
    void theMemoryLeftBoundsAFileSystemInMemory()
    {
        using Level = QueueResourceGuard::CgroupMemory;
        const QByteArray meminfo("MemTotal:       16000000 kB\nMemFree:  100 kB\n"
                                 "MemAvailable:    2000000 kB\nBuffers: 1 kB\n");
        QCOMPARE(QueueResourceGuard::memoryLeft(meminfo, {}), qint64(2000000) * 1024);
        QCOMPARE(QueueResourceGuard::memoryLeft(meminfo, { Level{ "max\n", "123\n" } }),
                 qint64(2000000) * 1024);
        QCOMPARE(QueueResourceGuard::memoryLeft(meminfo,
                                                { Level{ "max\n", "1\n" },
                                                  Level{ "1000000000\n", "400000000\n" } }),
                 qint64(600000000));
        QCOMPARE(QueueResourceGuard::memoryLeft(meminfo, { Level{ "1000\n", "5000\n" } }),
                 qint64(0)); // over its cap: nothing left
        QCOMPARE(QueueResourceGuard::memoryLeft(meminfo, { Level{ "1000\n", "" } }), qint64(-1));
        QCOMPARE(QueueResourceGuard::memoryLeft("MemTotal: 1 kB\n", {}), qint64(-1));
    }

    //! Roots on one file system are one storage. What sets hold there is said,
    //! never taken off the free space (it reflects them); what preparations of
    //! this session have still to write is. A room or a size that cannot be
    //! told fits nothing.
    void theGuardTakesOffOnlyWhatIsStillToBeWritten()
    {
        const QHash<QString, QString> storages{
            { QStringLiteral("/tmp/a"), QStringLiteral("disk") },
            { QStringLiteral("/alias/a"), QStringLiteral("disk") },
            { QStringLiteral("/ram"), QStringLiteral("ram") }
        };
        QHash<QString, qint64> free{ { QStringLiteral("disk"), 10'000'000 },
                                     { QStringLiteral("ram"), 1'000'000 } };
        QueueResourceGuard guard([&storages](const QString &root) {
            return storages.value(root);
        }, [&storages, &free](const QString &root) {
            return free.value(storages.value(root), -1);
        }, 1'000'000);
        HeldSet verified; // prepared, held, or kept by keepRar: on disk already
        verified.root = QStringLiteral("/alias/a");
        verified.bytes = 5'000'000;
        HeldSet foreign; // another session's, being written: its growth unknown here
        foreign.root = QStringLiteral("/tmp/a");
        foreign.bytes = 500;
        HeldSet running; // this session's preparation under way
        running.root = QStringLiteral("/tmp/a");
        running.bytes = 1'000'000;
        running.preparing = true;
        running.expected = 3'000'000;
        guard.setHeldSets({ verified, foreign, running });
        QCOMPARE(guard.storageOf(QStringLiteral("/alias/a")), QStringLiteral("disk"));
        QCOMPARE(guard.occupied(QStringLiteral("/tmp/a")), qint64(6'000'500));
        QCOMPARE(guard.upcoming(QStringLiteral("/alias/a")), qint64(2'000'000));
        QCOMPARE(guard.occupied(QStringLiteral("/ram")), qint64(0));
        // 10 MB free, 2 MB to come, 1 MB margin: 7 MB fit, not one byte more.
        QueueResourceGuard::Fit fit = guard.fits(7'000'000, QStringLiteral("/tmp/a"));
        QVERIFY(fit.fits);
        QCOMPARE(fit.required, qint64(8'000'000));
        QCOMPARE(fit.free, qint64(10'000'000));
        QCOMPARE(fit.upcoming, qint64(2'000'000));
        QVERIFY(!guard.fits(7'000'001, QStringLiteral("/alias/a")).fits);
        // Another storage, its own room.
        QVERIFY(!guard.fits(1, QStringLiteral("/ram")).fits); // the margin alone fills it
        free[QStringLiteral("ram")] = 3'000'000;
        QVERIFY(guard.fits(2'000'000, QStringLiteral("/ram")).fits);
        // Unknown: the size, the room, a preparation's own estimate.
        QVERIFY(!guard.fits(-1, QStringLiteral("/ram")).fits);
        free.remove(QStringLiteral("ram"));
        QVERIFY(!guard.fits(1, QStringLiteral("/ram")).fits);
        running.expected = -1;
        guard.setHeldSets({ verified, running });
        QVERIFY(!guard.fits(1, QStringLiteral("/tmp/a")).fits);
    }
};

QTEST_GUILESS_MAIN(tst_QueueScheduler)
#include "tst_QueueScheduler.moc"
