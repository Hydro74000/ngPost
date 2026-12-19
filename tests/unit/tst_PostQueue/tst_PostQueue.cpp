// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// PostQueue: capabilities from facts, durable-first mutations, stale views,
// strict ordering rules and the "post now" intent (plan_queue.md §3).
//
//========================================================================

#include "QueueTestHelpers.h"
#include "queue/InMemoryQueueStore.h"
#include "queue/PostQueue.h"

#include <QSignalSpy>
#include <QtTest>

#include <algorithm>
#include <functional>

using namespace queue;
using queuetest::makeOptions;

//! A history that keeps no password (HISTORY_STORE_PASSWORDS = false).
class ForgetfulStore : public InMemoryQueueStore
{
public:
    std::optional<QueueSnapshot> loadSnapshot(const QString &queueId, QString *error) const override
    {
        std::optional<QueueSnapshot> snapshot = InMemoryQueueStore::loadSnapshot(queueId, error);
        if (snapshot)
            for (QueueEntry &entry : snapshot->entries) {
                entry.options.job.rarPass.clear();
                entry.options.job.declaredPassword.clear();
            }
        return snapshot;
    }
};

class tst_PostQueue : public QObject
{
    Q_OBJECT

private:
    struct Fixture
    {
        InMemoryQueueStore store;
        PostQueue queue{ &store, QStringLiteral("session-A") };

        qint64 add(const QString &name, bool compress = false)
        {
            const QueueCommandResult r = queue.submit(makeOptions(name, compress), Origin::Quick);
            return r.ok() ? r.postIds.value(0) : 0;
        }
        QueueView v() const { return queue.view(); }
    };

    static QueueEntry entry(Lifecycle lifecycle, Slot slot = Slot::None)
    {
        QueueEntry e;
        e.postId = 1;
        e.lifecycle = lifecycle;
        e.slot = slot;
        e.options = makeOptions(QStringLiteral("e"));
        return e;
    }

private slots:
    //! Read again from a history that keeps no password, an entry the session
    //! knows as it was keeps the passwords only the session holds (66a.5).
    void aReloadKeepsTheSessionSecretsOfAnEntryReadBackAsItWas()
    {
        ForgetfulStore store;
        PostQueue queue(&store, QStringLiteral("session-A"));
        PersistedQueueOptions options = makeOptions(QStringLiteral("secret"), true);
        options.job.rarPass = QStringLiteral("s3cr3t");
        options.job.declaredPassword = QStringLiteral("declared");
        const QueueCommandResult submitted = queue.submit(options, Origin::Quick);
        QVERIFY(submitted.ok());
        const qint64 id = submitted.postIds.value(0);
        QString error;
        QVERIFY2(queue.load(&error), qPrintable(error));
        QCOMPARE(queue.find(id)->options.job.rarPass, QStringLiteral("s3cr3t"));
        QCOMPARE(queue.find(id)->options.job.declaredPassword, QStringLiteral("declared"));
        // A session that never knew it has nothing to keep.
        PostQueue other(&store, QStringLiteral("session-A"));
        QVERIFY2(other.load(&error), qPrintable(error));
        QVERIFY(other.find(id)->options.job.rarPass.isEmpty());
    }

    // --- capabilities ---------------------------------------------------------------
    void capabilitiesOfWaitingEntries()
    {
        QueueEntry e = entry(Lifecycle::Queued);
        QVERIFY(capability(Action::Edit, e).allowed);
        QVERIFY(capability(Action::Edit, e).reason.isEmpty());
        QVERIFY(!capability(Action::Remove, e).needsConfirmation);
        e.transferManifestEngaged = true; // a resume, back in Queued
        QCOMPARE(capability(Action::Edit, e).reason, QStringLiteral("manifest_engaged_restricted"));
        QVERIFY(capability(Action::Remove, e).needsConfirmation);
        e = entry(Lifecycle::Prepared);
        QCOMPARE(capability(Action::Edit, e).reason,
                 QStringLiteral("recipe_change_invalidates_artifacts"));
        QVERIFY(capability(Action::PostNow, e).allowed);
        // A set of no size recorded is asked about too (review 158).
        e.artifacts = { QStringLiteral("s"), 1, 0, 0, QString() };
        QVERIFY(capability(Action::Remove, e).needsConfirmation);
        e.artifacts = {};
        e.retainedSets = { { QStringLiteral("k"), 1, 0, 0, QString() } };
        QVERIFY(capability(Action::Remove, e).needsConfirmation);
    }

    void flagsOnlyRestrict()
    {
        QueueEntry e = entry(Lifecycle::Queued);
        e.held = true;
        QVERIFY(!capability(Action::PostNow, e).allowed);
        QVERIFY(capability(Action::PostNext, e).allowed); // still skipped once moved
        QVERIFY(capability(Action::Release, e).allowed);
        QVERIFY(!capability(Action::Hold, e).allowed);
        e = entry(Lifecycle::Posting, Slot::Transfer);
        e.blocked = { QStringLiteral("x"), {} };
        QVERIFY(!capability(Action::Move, e).allowed); // blocked never widens Posting
        QVERIFY(!capability(Action::PostNow, e).allowed);
    }

    void capabilitiesOfBusyEntries()
    {
        QueueEntry e = entry(Lifecycle::Posting, Slot::Transfer);
        QVERIFY(!capability(Action::Move, e).allowed);
        QCOMPARE(capability(Action::Hold, e).reason, QStringLiteral("interruption_kept"));
        QVERIFY(capability(Action::Remove, e).needsConfirmation);
        for (Lifecycle l : { Lifecycle::Quiescing, Lifecycle::Recovering }) {
            e = entry(l, Slot::Transfer);
            for (Action a :
                 { Action::Move, Action::Hold, Action::Remove, Action::Duplicate, Action::Edit })
                QVERIFY(!capability(a, e).allowed);
            // A restoration's recovery is replayed until it is over (lot C6.4).
            QCOMPARE(capability(Action::Revalidate, e).allowed, l == Lifecycle::Recovering);
            e.blocked = { QStringLiteral("quiesce_failed"), {} };
            QVERIFY(capability(Action::Revalidate, e).allowed);
        }
        e = entry(Lifecycle::Finalizing);
        QVERIFY(!capability(Action::Remove, e).allowed);
        QVERIFY(!capability(Action::AbandonPlanning, e).allowed);
        e.blocked = { QStringLiteral("finalization_failed"), {} };
        QVERIFY(capability(Action::RetryFinalization, e).allowed);
        QVERIFY(capability(Action::AbandonPlanning, e).needsConfirmation);
    }

    void capabilitiesOutsideTheSession()
    {
        QueueEntry e = entry(Lifecycle::Queued);
        e.domain = Domain::Deferred;
        QCOMPARE(capability(Action::Move, e).reason, QStringLiteral("maintenance_only"));
        QVERIFY(capability(Action::Remove, e).allowed);
        QVERIFY(!capability(Action::PostNow, e).allowed);
        e.domain = Domain::Foreign;
        QVERIFY(!capability(Action::Remove, e).allowed);
        e.domain = Domain::Session;
        QueueFacts switching;
        switching.intentSwitching = true;
        QVERIFY(!capability(Action::Hold, e, switching).allowed);
    }

    // --- durable first --------------------------------------------------------------
    void submitAppendsAndAssignsIdentities()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(a > 0 && b > 0 && a != b);
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b }));
        QCOMPARE(f.queue.find(a)->runNo, 1);
        QVERIFY(!f.queue.find(a)->runId.isEmpty());
        QCOMPARE(f.queue.find(b)->name, QStringLiteral("b"));
        QCOMPARE(f.queue.find(b)->sourceBytes, qint64(1000));
    }

    void storeFailureLeavesMemoryUntouched()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QSignalSpy changed(&f.queue, &PostQueue::changed);
        f.store.failNextCommits(4);
        QCOMPARE(f.queue.submit(makeOptions(QStringLiteral("c")), Origin::Auto).errorCode,
                 QStringLiteral("store_failed"));
        QCOMPARE(f.queue.move({ b }, 0, f.v()).errorCode, QStringLiteral("store_failed"));
        QCOMPARE(f.queue.setHeld({ a }, true, f.v()).errorCode, QStringLiteral("store_failed"));
        QCOMPARE(f.queue.remove({ a }, RemovePolicy::Default, f.v()).errorCode,
                 QStringLiteral("store_failed"));
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b }));
        QVERIFY(!f.queue.find(a)->held);
        QCOMPARE(changed.count(), 0);
    }

    void staleViewsAreRejected()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const QueueView seen = f.v();
        QVERIFY(f.queue.move({ b }, 0, seen).ok());
        QCOMPARE(f.queue.move({ a }, 0, seen).errorCode,
                 QStringLiteral("stale_view")); // order moved on
        const QueueView fresh = f.v();
        QVERIFY(f.queue.setHeld({ a }, true, fresh).ok());
        QCOMPARE(f.queue.setHeld({ a }, false, fresh).errorCode,
                 QStringLiteral("stale_view")); // recipe
        QCOMPARE(f.queue.setHeld({ a }, false, f.v()).status, QueueCommandResult::Status::Done);
    }

    // --- ordering -----------------------------------------------------------------------
    void moveKeepsTheRelativeOrderOfASelection()
    {
        Fixture f;
        QList<qint64> ids;
        for (const char *n : { "a", "b", "c", "d", "e" })
            ids << f.add(QLatin1String(n));
        QVERIFY(f.queue.move({ ids[3], ids[1] }, 0, f.v()).ok());
        QCOMPARE(f.queue.order(), (QList<qint64>{ ids[1], ids[3], ids[0], ids[2], ids[4] }));
        QVERIFY(f.queue.moveToEdge({ ids[1] }, Edge::Bottom, f.v()).ok());
        QCOMPARE(f.queue.order().last(), ids[1]);
    }

    void theActiveEntryKeepsTheFirstPlace()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(b));
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a, c }));
        QCOMPARE(f.queue.move({ c }, 0, f.v()).errorCode, QStringLiteral("before_active"));
        QCOMPARE(f.queue.move({ b }, 2, f.v()).errorCode, QStringLiteral("active"));
        QVERIFY(f.queue.postNext({ c }, f.v()).ok());
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, c, a }));
    }

    // --- post now -----------------------------------------------------------------------
    void postNowWithoutActiveIsAMoveToTheTop()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QCOMPARE(f.queue.postNow(b, f.v()).status, QueueCommandResult::Status::Done);
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
        QVERIFY(f.queue.intent().isNull());
    }

    void postNowReservesTheSecondPlace()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        QVERIFY(f.queue.engineActivate(a));
        QCOMPARE(f.queue.postNow(d, f.v()).status, QueueCommandResult::Status::InProgress);
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, d, b, c }));
        QCOMPARE(f.queue.intent().targetPostId, d);
        QCOMPARE(f.queue.intent().activeRunId, f.queue.find(a)->runId);
        QVERIFY(f.queue.postNext({ c }, f.v()).ok());
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, d, c, b })); // after the target
        QCOMPARE(f.queue.move({ b }, 1, f.v()).errorCode, QStringLiteral("intent_pending"));
        QCOMPARE(f.queue.postNow(c, f.v()).errorCode, QStringLiteral("intent_exists"));
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        QVERIFY(f.queue.postNow(c, f.v(), true).ok()); // explicit replacement
        QCOMPARE(f.queue.intent().targetPostId, c);
        QCOMPARE(dropped.count(), 0);
        QVERIFY(f.queue.moveToEdge({ c }, Edge::Bottom, f.v()).ok()); // moving the target cancels
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(dropped.count(), 1);
    }

    //! A move planned, as a drag asks it while it hovers: written nowhere,
    //! refused as the move itself is, the post being sent said before the
    //! place kept for a "post now" (lot C7b.6c, design 158).
    void aMoveIsPlannedAsItIsDoneWithoutWriting()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        const qint64 d = f.add(QStringLiteral("d"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.postNow(c, f.v()).ok());
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b, d }));
        const QueueView seen = f.v();
        const int commits = f.store.commitCount();
        // Above the post being sent, then on the place kept: each its own
        // reason, the same for the plan and for the move.
        for (const auto &[index, code] :
             { std::pair(0, "before_active"), std::pair(1, "intent_pending") }) {
            QCOMPARE(f.queue.planMove({ d }, index, seen).error, QString::fromLatin1(code));
            QCOMPARE(f.queue.move({ d }, index, seen).errorCode, QString::fromLatin1(code));
        }
        // Moved along, the post waiting to be posted now frees its place.
        QVERIFY(f.queue.planMove({ c, b }, 1, seen).error.isEmpty());
        // Already there: allowed, nothing to change.
        PostQueue::MovePlan plan = f.queue.planMove({ d, b }, 2, seen);
        QVERIFY(plan.error.isEmpty());
        QCOMPARE(plan.index, 2);
        QCOMPARE(plan.moving, (QList<qint64>{ b, d }));
        QVERIFY(!plan.changes);
        plan = f.queue.planMove({ d }, 2, seen);
        QCOMPARE(plan.index, 2);
        QCOMPARE(plan.order, (QList<qint64>{ a, c, d, b }));
        QVERIFY(plan.changes);
        QCOMPARE(f.store.commitCount(), commits); // planned only
        QCOMPARE(f.v().orderRevision, seen.orderRevision);
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, c, b, d }));
        // Done, it is what was planned; planned again on the view of before,
        // it is refused as the move would be.
        QVERIFY(f.queue.move({ d }, 2, seen).ok());
        QCOMPARE(f.queue.order(), plan.order);
        QCOMPARE(f.queue.planMove({ b }, 3, seen).error, QStringLiteral("stale_view"));
        QCOMPARE(f.queue.move({ b }, 3, seen).errorCode, QStringLiteral("stale_view"));
    }

    //! A restored lot set aside (lot C7a.3): its entries, none running, go to
    //! the end of the "not restored" domain in one commit; a "post now"
    //! towards one of them goes too.
    void deferredEntriesLeaveTheSession()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.postNow(c, f.v()).ok());
        QCOMPARE(f.queue.deferEntries({ a }).errorCode, QStringLiteral("running"));
        QSignalSpy dropped(&f.queue, &PostQueue::intentDropped);
        const int commits = f.store.commitCount();
        QVERIFY(f.queue.deferEntries({ b, c }).ok());
        QCOMPARE(f.store.commitCount(), commits + 1);
        QCOMPARE(f.queue.order(), QList<qint64>{ a });
        QCOMPARE(f.queue.order(Domain::Deferred), (QList<qint64>{ b, c })); // as asked
        QCOMPARE(f.queue.find(b)->domain, Domain::Deferred);
        QVERIFY(f.queue.intent().isNull());
        QCOMPARE(dropped.size(), 1);
        QCOMPARE(f.queue.deferEntries({ b }).errorCode, QStringLiteral("not_in_session"));
    }

    //! A lot kept "not restored" taken up again (lot C7b.3): at the end of the
    //! session, in its own order, held and blocked as it was, in one commit;
    //! only as it was shown, and never half of it if the store refuses.
    void aDeferredLotIsRestoredAtTheEndOfTheSession()
    {
        Fixture f;
        const qint64 s = f.add(QStringLiteral("s"));
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue.setHeld({ b }, true, f.v()).ok());
        QVERIFY(f.queue.engineBlock(c, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        QVERIFY(f.queue.deferEntries({ a, b, c }).ok());
        f.queue.setPaused(true);
        const QueueView shown = f.queue.view(Domain::Deferred);
        QCOMPARE(f.queue.restoreDeferred({ a }, f.v()).errorCode, QStringLiteral("other_domain"));
        // The store refuses: nothing moves.
        f.store.failNextCommits(1);
        QCOMPARE(f.queue.restoreDeferred({ c, a, b }, shown).errorCode,
                 QStringLiteral("store_failed"));
        QCOMPARE(f.queue.order(Domain::Deferred), (QList<qint64>{ a, b, c }));
        const int commits = f.store.commitCount();
        QSignalSpy changed(&f.queue, &PostQueue::entryChanged);
        QVERIFY(f.queue.restoreDeferred({ c, a, b }, shown).ok());
        QCOMPARE(f.store.commitCount(), commits + 1);
        QCOMPARE(f.store.lastUpserts(), 0); // placed by the orders alone (128.2)
        // Each said changed, as a global cancel under way waits for (129.1);
        // the session's own post, left in its place, is not.
        QList<qint64> said;
        for (const QList<QVariant> &signal : std::as_const(changed))
            said << signal.at(0).toLongLong();
        QList<qint64> lot{ a, b, c };
        std::sort(said.begin(), said.end());
        std::sort(lot.begin(), lot.end());
        QCOMPARE(said, lot);
        QCOMPARE(f.queue.order(), (QList<qint64>{ s, a, b, c })); // the lot's order
        QVERIFY(f.queue.order(Domain::Deferred).isEmpty());
        QVERIFY(f.queue.find(b)->held);
        QVERIFY(f.queue.find(c)->blocked.isBlocked());
        QCOMPARE(f.queue.find(a)->domain, Domain::Session);
        QVERIFY(f.queue.isPaused()); // its pause left as it is
        // So written: read again, they are the session's.
        QString error;
        const std::optional<QueueSnapshot> read = f.store.loadSnapshot(f.queue.view().queueId,
                                                                       &error);
        QVERIFY(read);
        for (const QueueEntry &entry : read->entries)
            QCOMPARE(entry.domain, Domain::Session);
        // A view of the lot older than a change is refused.
        QVERIFY(f.queue.deferEntries({ a }).ok());
        const QueueView before = f.queue.view(Domain::Deferred);
        QVERIFY(f.queue.deferEntries({ b }).ok());
        QCOMPARE(f.queue.restoreDeferred({ a }, before).errorCode, QStringLiteral("stale_view"));
    }

    void intentIsDroppedByHoldEditRemoveAndCancel()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.engineActivate(a));
        auto arm = [&] { QVERIFY(f.queue.postNow(b, f.v()).ok()); };
        arm();
        QVERIFY(f.queue.setHeld({ b }, true, f.v()).ok());
        QVERIFY(f.queue.intent().isNull());
        QVERIFY(f.queue.setHeld({ b }, false, f.v()).ok());
        arm();
        PersistedQueueOptions edited = f.queue.find(b)->options;
        edited.job.grpList << QStringLiteral("alt.binaries.other");
        QVERIFY(f.queue.edit(b, edited, f.v()).ok());
        QVERIFY(f.queue.intent().isNull());
        arm();
        const QString id = f.queue.intent().intentId;
        QCOMPARE(f.queue.cancelPostNow(QStringLiteral("other")).errorCode,
                 QStringLiteral("stale_view"));
        QVERIFY(f.queue.cancelPostNow(id).ok());
        QCOMPARE(f.queue.order(), (QList<qint64>{ a, b })); // cancelling keeps the order
        arm();
        QVERIFY(f.queue.remove({ b }, RemovePolicy::Default, f.v()).ok());
        QVERIFY(f.queue.intent().isNull());
    }

    void commitSwitchPutsTheTargetFirstOnlyIfStillValid()
    {
        for (bool valid : { true, false }) {
            Fixture f;
            const qint64 a = f.add(QStringLiteral("a"));
            const qint64 b = f.add(QStringLiteral("b"));
            const qint64 c = f.add(QStringLiteral("c"));
            QVERIFY(f.queue.engineActivate(a));
            QVERIFY(f.queue.postNow(c, f.v()).ok());
            QVERIFY(f.queue.engineSetIntentSwitching());
            QVERIFY(!f.queue.capabilityOf(Action::Hold, c).allowed); // switching locks the target
            if (!valid)
                QVERIFY(f.queue.engineBlock(c,
                                            { QStringLiteral("sources_missing"), {} },
                                            Lifecycle::Queued));
            const QString oldRun = f.queue.find(a)->runId;
            QVERIFY(f.queue.engineCommitSwitch(true));
            QVERIFY(f.queue.intent().isNull());
            QCOMPARE(f.queue.order(),
                     valid ? (QList<qint64>{ c, a, b }) : (QList<qint64>{ a, c, b }));
            const QueueEntry *old = f.queue.find(a);
            QCOMPARE(old->lifecycle, Lifecycle::Queued);
            QVERIFY(old->transferManifestEngaged);
            QVERIFY(old->runId != oldRun);
            QCOMPARE(old->runNo, 2);
            QCOMPARE(f.store.interruptionsRecorded(oldRun), 1);
        }
    }

    // --- edit, duplicate, remove ------------------------------------------------------------
    void editRulesFollowTheFacts()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        PersistedQueueOptions changed = f.queue.find(a)->options;
        changed.job.rarName = QStringLiteral("other");
        QVERIFY(f.queue.engineRecordPrepared(a, { QStringLiteral("set1"), 1, 0, 500, QString() }));
        QVERIFY(f.queue.edit(a, changed, f.v()).ok()); // recipe change invalidates artifacts
        QCOMPARE(f.queue.find(a)->lifecycle, Lifecycle::Queued);
        QVERIFY(f.queue.find(a)->artifacts.isNull());
        QVERIFY(f.queue.find(a)->retainedSets.isEmpty()); // keepRar off: nothing kept

        QVERIFY(f.queue.engineInterrupt(a, true, false, true)); // now a resume
        PersistedQueueOptions keep = f.queue.find(a)->options;
        keep.job.keepRar = true;
        QVERIFY(f.queue.edit(a, keep, f.v()).ok());
        PersistedQueueOptions groups = f.queue.find(a)->options;
        groups.job.grpList << QStringLiteral("g2");
        QCOMPARE(f.queue.edit(a, groups, f.v()).errorCode, QStringLiteral("manifest_engaged"));
        PersistedQueueOptions del = f.queue.find(a)->options;
        del.job.delFilesAfterPost = true;
        QCOMPARE(f.queue.edit(a, del, f.v()).errorCode, QStringLiteral("manifest_engaged"));
    }

    void deletingTheSourcesFromNowPreparesThemAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QVERIFY(f.queue.engineRecordPrepared(a, { QStringLiteral("set1"), 1, 0, 500, QString() }));
        PersistedQueueOptions del = f.queue.find(a)->options;
        del.job.delFilesAfterPost = true;
        QVERIFY(f.queue.edit(a, del, f.v()).ok());
        QCOMPARE(f.queue.find(a)->lifecycle, Lifecycle::Queued);
        QVERIFY(f.queue.find(a)->artifacts.isNull());
        // Deleting no more: the set prepared since stays.
        QVERIFY(f.queue.engineRecordPrepared(
            a,
            { QStringLiteral("set2"), 2, f.queue.find(a)->recipeRevision, 500, QString() }));
        del.job.delFilesAfterPost = false;
        QVERIFY(f.queue.edit(a, del, f.v()).ok());
        QCOMPARE(f.queue.find(a)->lifecycle, Lifecycle::Prepared);
        QCOMPARE(f.queue.find(a)->artifacts.id, QStringLiteral("set2"));
    }

    void aFailedLoadLeavesTheQueueAsItWas()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue.move({ b }, 0, f.v()).ok());
        const quint64 revision = f.v().orderRevision;
        f.store.failNextLoad();
        QString error;
        QVERIFY(!f.queue.load(&error));
        QCOMPARE(error, QStringLiteral("injected_failure"));
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
        // Read back: the same entries, order and revision.
        QVERIFY(f.queue.load());
        QCOMPARE(f.queue.order(), (QList<qint64>{ b, a }));
        QCOMPARE(f.v().orderRevision, revision);
    }

    void aRecipeItsGuardRefusesIsNeverWritten()
    {
        Fixture f;
        f.queue.setRecipeGuard([](const PersistedQueueOptions &o) {
            return o.job.obfuscateFileName ? QStringLiteral("refused_here") : QString();
        });
        PersistedQueueOptions refused = makeOptions(QStringLiteral("r"), true);
        refused.job.obfuscateFileName = true;
        QCOMPARE(f.queue.submit(refused, Origin::Quick).errorCode, QStringLiteral("refused_here"));
        QVERIFY(f.queue.order().isEmpty());
        QCOMPARE(f.store.commitCount(), 0); // nothing written
        // Edited into what it refuses: the entry stays as it was.
        const qint64 a = f.add(QStringLiteral("a"), true);
        PersistedQueueOptions edited = f.queue.find(a)->options;
        edited.job.obfuscateFileName = true;
        QCOMPARE(f.queue.edit(a, edited, f.v()).errorCode, QStringLiteral("refused_here"));
        QVERIFY(!f.queue.find(a)->options.job.obfuscateFileName);
        // An entry it would refuse now is not duplicated either.
        f.queue.setRecipeGuard([](const PersistedQueueOptions &o) {
            return o.job.doCompress ? QStringLiteral("refused_here") : QString();
        });
        QCOMPARE(f.queue.duplicate(a, f.v()).errorCode, QStringLiteral("refused_here"));
        QCOMPARE(f.queue.order(), QList<qint64>{ a });
    }

    void keepRarRetainsInvalidatedArtifacts()
    {
        Fixture f;
        PersistedQueueOptions o = makeOptions(QStringLiteral("k"), true);
        o.job.keepRar = true;
        const qint64 a = f.queue.submit(o, Origin::Auto).postIds.value(0);
        QVERIFY(f.queue.engineRecordPrepared(a, { QStringLiteral("set1"), 1, 0, 500, QString() }));
        o.job.rarName = QStringLiteral("again");
        QVERIFY(f.queue.edit(a, o, f.v()).ok());
        QCOMPARE(f.queue.find(a)->retainedSets.size(), 1);
        QCOMPARE(f.queue.find(a)->retainedBytes(), qint64(500));
    }

    void duplicateGetsItsOwnPostAndPath()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        bool rerolled = false;
        f.queue.setRerollFunction([&rerolled](PersistedQueueOptions &) { rerolled = true; });
        const QueueCommandResult r = f.queue.duplicate(a, f.v());
        QVERIFY(r.ok());
        const qint64 copy = r.postIds.value(0);
        QVERIFY(copy != a);
        QVERIFY(rerolled);
        QVERIFY(f.queue.find(copy)->options.job.nzbFilePath.endsWith(QStringLiteral("a (2).nzb")));
        QCOMPARE(f.queue.order().last(), copy);
        QVERIFY(!f.queue.find(copy)->blocked.isBlocked());
    }

    //! What an admission checked is for it only: never kept with its entry,
    //! so a duplicate is checked as itself (review 76.3).
    void admittedSourcesAreNotKeptWithTheEntry()
    {
        Fixture f;
        PersistedQueueOptions options = makeOptions(QStringLiteral("a"), false);
        options.admittedSources.insert(QStringLiteral("/somewhere/a.bin"), PathIdentity{});
        const QueueCommandResult r = f.queue.submit(options, Origin::Quick);
        QVERIFY(r.ok());
        const qint64 a = r.postIds.value(0);
        QVERIFY(f.queue.find(a)->options.admittedSources.isEmpty());
        const QueueCommandResult copy = f.queue.duplicate(a, f.v());
        QVERIFY(copy.ok());
        QVERIFY(f.queue.find(copy.postIds.value(0))->options.admittedSources.isEmpty());
    }

    void duplicateWaitsForSourcesStillRenamed()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineSetSourceJournal(a, true));
        const QueueCommandResult r = f.queue.duplicate(a, f.v());
        QVERIFY(r.ok());
        QCOMPARE(f.queue.find(r.postIds.value(0))->blocked.code,
                 QStringLiteral("sources_pending_recovery"));
        QVERIFY(f.queue.engineSetSourceJournal(a, false));
        QVERIFY(!f.queue.find(f.queue.duplicate(a, f.v()).postIds.value(0))->blocked.isBlocked());
    }

    void removingARuntimeEntryAsksItsRuntime()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineBeginPreparation(b, { QStringLiteral("s"), 1, 0, 0, QString() }));
        QSignalSpy requests(&f.queue, &PostQueue::runtimeActionRequested);
        const QueueCommandResult r = f.queue.remove({ a, b }, RemovePolicy::Default, f.v());
        QCOMPARE(r.status, QueueCommandResult::Status::InProgress);
        QCOMPARE(requests.count(), 2);
        QCOMPARE(requests.at(0).at(1).value<RuntimeRequest>(), RuntimeRequest::StopTransfer);
        QCOMPARE(requests.at(1).at(1).value<RuntimeRequest>(), RuntimeRequest::CancelPreparation);
        QCOMPARE(f.queue.order().size(), 2); // they leave only once their runtime confirmed
    }

    void resumeEntersUnderANewRun()
    {
        Fixture f;
        const PersistedQueueOptions o = makeOptions(QStringLiteral("r"), true, true);
        const QueueCommandResult admitted = f.queue.enqueueExisting(77, o, Origin::Resume);
        QVERIFY(admitted.ok());
        QCOMPARE(admitted.postIds, QList<qint64>{ 77 });
        const QueueEntry *entry = f.queue.find(77);
        QVERIFY(entry);
        QCOMPARE(entry->runNo, 1);
        QVERIFY(entry->transferManifestEngaged);
        QVERIFY(entry->isReady()); // a resume never packs again
        QCOMPARE(f.queue.order(), QList<qint64>{ 77 });
        QCOMPARE(f.queue.enqueueExisting(77, o, Origin::Resume).errorCode,
                 QStringLiteral("already_queued"));
    }

    void finalizationFollowsItsRun()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineActivate(a));
        const QString run = f.queue.find(a)->runId;
        AttemptResult result;
        result.postId = a;
        result.runId = QStringLiteral("not-this-one");
        result.result = QStringLiteral("success");
        QVERIFY(!f.queue.engineRecordResult(result)); // a replaced run
        QVERIFY(!f.queue.engineFinishFinalization(a, run, FinalizationStep::Kind::Complete));
        result.runId = run;
        result.activeMs = 1200;
        QVERIFY(f.queue.engineRecordResult(result));
        QCOMPARE(f.queue.find(a)->lifecycle, Lifecycle::Finalizing);
        QVERIFY(f.store.resultOf(run));
        result.result = QStringLiteral("failed");
        QVERIFY(!f.queue.engineRecordResult(result)); // contradicts F1
        QSignalSpy removed(&f.queue, &PostQueue::entryRemoved);
        QVERIFY(f.queue.engineFinishFinalization(a, run, FinalizationStep::Kind::Complete));
        QCOMPARE(removed.size(), 1);
        QVERIFY(!f.queue.find(a));
        QVERIFY(f.queue.order().isEmpty());
        QCOMPARE(f.store.finalizationOf(run), FinalizationStep::Kind::Complete);
        QVERIFY(!f.store.isReleased(a));
        QVERIFY(f.queue.engineReleaseOwnership(a));
        QVERIFY(f.store.isReleased(a));
    }

    void abandonNeedsNoResult()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineActivate(a));
        const QString run = f.queue.find(a)->runId;
        QVERIFY(f.queue.engineFinishFinalization(a, run, FinalizationStep::Kind::Abandon));
        QVERIFY(!f.queue.find(a));
        QCOMPARE(f.store.finalizationOf(run), FinalizationStep::Kind::Abandon);
    }

    void keepForRestartRecordsTheTimeOfItsRun()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineActivate(a));
        const QString run = f.queue.find(a)->runId;
        QVERIFY(f.queue.engineKeepForRestart(a, run, 2500, false, false, false));
        QCOMPARE(f.store.keptActiveMs(run), qint64(2500));
        QVERIFY(f.queue.find(a)->runId != run);
        QVERIFY(!f.queue.engineKeepForRestart(a, run, 2500, false, false, false));
        QCOMPARE(f.store.keptActiveMs(run), qint64(2500));
    }

    void aResultIsKeptAsFirstRecorded()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineActivate(a));
        const QString run = f.queue.find(a)->runId;
        AttemptResult first;
        first.postId = a;
        first.runId = run;
        first.result = QStringLiteral("success");
        first.activeMs = 1000;
        QVERIFY(f.queue.engineRecordResult(first));
        AttemptResult again = first;
        again.activeMs = 9000; // a repeat after a lost answer
        QVERIFY(f.queue.engineRecordResult(again));
        QCOMPARE(f.store.resultOf(run)->activeMs, qint64(1000));
        QVERIFY(!f.queue.engineKeepForRestart(a, run, 0, false, false, true)); // F1 engaged
        // Two contradicting results in one transaction are refused.
        const qint64 b = f.add(QStringLiteral("b"));
        QueueTransaction tx;
        AttemptResult ok;
        ok.postId = b;
        ok.runId = f.queue.find(b)->runId;
        ok.result = QStringLiteral("success");
        AttemptResult ko = ok;
        ko.result = QStringLiteral("failed");
        tx.results << ok << ko;
        tx.expectedRevisions.insert(b, f.queue.find(b)->recipeRevision);
        QCOMPARE(f.store.commit(tx).error, QStringLiteral("contradictory_result"));
        QVERIFY(!f.store.resultOf(ok.runId));
        // Nor a result and a restart of the same run.
        QueueTransaction restart;
        restart.results << ok;
        restart.renewRuns << b;
        restart.expectedRuns.insert(b, ok.runId);
        restart.expectedRevisions.insert(b, f.queue.find(b)->recipeRevision);
        QCOMPARE(f.store.commit(restart).error, QStringLiteral("conflicting_operations"));
        QVERIFY(!f.store.resultOf(ok.runId));
    }

    void interruptionRenewsTheRunOnce()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString first = f.queue.find(a)->runId;
        QVERIFY(f.queue.engineActivate(a));
        QVERIFY(f.queue.engineInterrupt(a, true, true, true));
        const QueueEntry *e = f.queue.find(a);
        QCOMPARE(e->lifecycle, Lifecycle::Queued);
        QVERIFY(e->held);
        QVERIFY(e->transferManifestEngaged);
        QCOMPARE(e->runNo, 2);
        QVERIFY(e->runId != first);
        QCOMPARE(f.store.interruptionsRecorded(first), 1);
        QCOMPARE(f.store.interruptionsRecorded(e->runId), 0);
    }

    void aRestorationIsDecidedOnTheFactsInTheirOrder()
    {
        struct Case
        {
            const char *name;
            std::function<void(QueueEntry &, RestoreFacts &, RestoreChecks &)> setup;
            RestoreStep step;
            const char *reason;
            bool interrupt;
            bool reroll;
        };
        using Secret = RestoreChecks::Secret;
        const auto whole = [](RestoreFacts &f, int remaining) {
            f.hasFiles = f.manifestComplete = true;
            f.filesRemaining = remaining;
            f.articleSize = 16384;
        };
        const QList<Case> cases{
            { "unreadable recipe kept",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &) {
            e.blocked = { QStringLiteral("options_unreadable"), {} };
            f.runState = QStringLiteral("posting");
        },
              RestoreStep::Keep,
              "",
              false,
              false },
            { "a source in the way blocks",
              [](QueueEntry &, RestoreFacts &, RestoreChecks &c) {
            c.recoveryDone = false;
            c.recoveryBlock = QStringLiteral("source_blocked");
        },
              RestoreStep::Block,
              "source_blocked",
              false,
              false },
            { "recovery under way",
              [](QueueEntry &, RestoreFacts &, RestoreChecks &c) { c.recoveryDone = false; },
              RestoreStep::Recover,
              "",
              false,
              false },
            { "sources still away",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) { f.unsettledMoves = true; },
              RestoreStep::Recover,
              "",
              false,
              false },
            { "tool not proven stopped",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("preparing");
            f.setToolState = QStringLiteral("running");
        },
              RestoreStep::Recover,
              "",
              false,
              false },
            { "a stop that could not be proven waits",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &c) {
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("unproven");
            c.setIntact = true;
        },
              RestoreStep::Recover,
              "",
              false,
              false },
            // macOS: nothing more will ever be known of a tool that ended on its
            // own; its set is posted again, as its first activation posted it.
            { "a tool that only exited is no wait",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            e.held = true;
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("exited");
            f.runState = QStringLiteral("preparing");
            c.setIntact = true;
        },
              RestoreStep::Prepared,
              "",
              false,
              false },
            { "finished leaves",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            f.finalization = QStringLiteral("complete");
        },
              RestoreStep::Retire,
              "",
              false,
              false },
            { "abandoned leaves",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            f.finalization = QStringLiteral("abandoned");
        },
              RestoreStep::Retire,
              "",
              false,
              false },
            { "nzb pending, articles left",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 2);
            f.finalization = QStringLiteral("nzb_pending");
            f.runState = QStringLiteral("settling");
        },
              RestoreStep::Finalize,
              "",
              false,
              false },
            { "everything posted, no result",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 0);
            f.runState = QStringLiteral("posting");
        },
              RestoreStep::Finalize,
              "",
              false,
              false },
            { "manifest begun, not whole",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            f.hasFiles = true;
            f.runState = QStringLiteral("posting");
        },
              RestoreStep::Block,
              "manifest_incomplete",
              true,
              false },
            { "manifest whose geometry disagrees",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 0);
            f.articleSize = -1;
        },
              RestoreStep::Block,
              "manifest_incomplete",
              false,
              false },
            { "result recorded, a finalization",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 1);
            f.articleSize = -1;
            f.resultRecorded = true;
            f.runState = QStringLiteral("settling");
        },
              RestoreStep::Finalize,
              "",
              false,
              false },
            { "manifest contradicted",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 1);
            f.manifestConsistent = false;
        },
              RestoreStep::Block,
              "manifest_incomplete",
              false,
              false },
            { "resume, sources changed",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &c) {
            whole(f, 1);
            c.sourcesAvailable = false;
        },
              RestoreStep::Block,
              "sources_changed",
              false,
              false },
            { "resume, secret lost",
              [&whole](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            whole(f, 1);
            e.options.passwordOrigin = PasswordOrigin::Generated;
            c.secret = Secret::Missing;
        },
              RestoreStep::Block,
              "password_required",
              false,
              false },
            { "resume of a cut transfer",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 1);
            f.runState = QStringLiteral("posting");
        },
              RestoreStep::Resume,
              "",
              true,
              false },
            { "resume of a set whose tool only exited",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 1);
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("exited");
            f.runState = QStringLiteral("posting");
        },
              RestoreStep::Resume,
              "",
              true,
              false },
            { "resume already interrupted once",
              [&whole](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            whole(f, 1);
            f.runState = QStringLiteral("queued");
        },
              RestoreStep::Resume,
              "",
              false,
              false },
            { "verified set intact, held since",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            e.held = true;
            e.recipeRevision = 7;
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("stopped_verified");
            f.runState = QStringLiteral("preparing");
            c.setIntact = true;
        },
              RestoreStep::Prepared,
              "",
              false,
              false },
            { "activation cut before its manifest, set intact",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            e.lifecycle = Lifecycle::Posting;
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("idle");
            f.runState = QStringLiteral("posting");
            c.setIntact = true;
        },
              RestoreStep::Prepared,
              "",
              true,
              false },
            { "generated secret lost before transfer",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            e.options.passwordOrigin = PasswordOrigin::Generated;
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("idle");
            f.runState = QStringLiteral("preparing");
            c.setIntact = true;
            c.secret = Secret::Missing;
        },
              RestoreStep::Requeue,
              "",
              true,
              true },
            { "secret lost, what it would be prepared from changed",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            e.options.passwordOrigin = PasswordOrigin::Generated;
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("idle");
            c.setIntact = true;
            c.secret = Secret::Missing;
            c.recipeSourcesAvailable = false;
        },
              RestoreStep::Block,
              "sources_changed",
              false,
              false },
            { "fixed secret lost before transfer",
              [](QueueEntry &e, RestoreFacts &, RestoreChecks &c) {
            e.options.passwordOrigin = PasswordOrigin::Fixed;
            c.secret = Secret::Missing;
        },
              RestoreStep::Block,
              "password_confirm",
              false,
              false },
            { "provided secret lost",
              [](QueueEntry &e, RestoreFacts &, RestoreChecks &c) {
            e.options.passwordOrigin = PasswordOrigin::Provided;
            c.secret = Secret::Missing;
        },
              RestoreStep::Block,
              "password_required",
              false,
              false },
            { "verified set changed on disk",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("idle");
            f.runState = QStringLiteral("preparing");
        },
              RestoreStep::Requeue,
              "",
              true,
              false },
            { "preparation cut",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &) {
            e.lifecycle = Lifecycle::Preparing;
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("preparing");
            f.setToolState = QStringLiteral("stopped_verified");
            f.runState = QStringLiteral("preparing");
        },
              RestoreStep::Requeue,
              "",
              true,
              false },
            { "nothing begun",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &) {
            f.runState = QStringLiteral("queued");
        },
              RestoreStep::Keep,
              "",
              false,
              false },
            { "activation cut before its manifest",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &) {
            e.lifecycle = Lifecycle::Posting;
            f.runState = QStringLiteral("posting");
        },
              RestoreStep::Requeue,
              "",
              true,
              false },
            { "what it would prepare from changed",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &c) {
            f.runState = QStringLiteral("preparing");
            c.recipeSourcesAvailable = false;
        },
              RestoreStep::Block,
              "sources_changed",
              true,
              false },
            { "a set whose folder is not provably its own",
              [](QueueEntry &, RestoreFacts &f, RestoreChecks &c) {
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("preparing");
            f.setToolState = QStringLiteral("idle");
            c.setAmbiguous = true;
        },
              RestoreStep::Block,
              "workspace_ambiguous",
              false,
              false },
            { "archived again without the arguments it could not keep",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &) {
            e.options.job.doCompress = true;
            e.options.omittedFields = { QStringLiteral("rarArgs") };
            f.runState = QStringLiteral("queued");
        },
              RestoreStep::Block,
              "options_reentry",
              false,
              false },
            { "its set stands: no archiver to run",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &c) {
            e.options.job.doCompress = true;
            e.options.omittedFields = { QStringLiteral("rarArgs") };
            f.setId = QStringLiteral("s");
            f.setState = QStringLiteral("verified");
            f.setToolState = QStringLiteral("idle");
            c.setIntact = true;
        },
              RestoreStep::Prepared,
              "",
              false,
              false },
            { "a restoration's block lifted",
              [](QueueEntry &e, RestoreFacts &f, RestoreChecks &) {
            e.blocked = { QStringLiteral("sources_changed"), {} };
            f.runState = QStringLiteral("queued");
        },
              RestoreStep::Requeue,
              "",
              false,
              false },
        };
        for (const Case &c : cases) {
            QueueEntry entry;
            entry.postId = 1;
            RestoreFacts facts;
            facts.runState = QStringLiteral("queued");
            facts.finalization = QStringLiteral("none");
            RestoreChecks checks;
            c.setup(entry, facts, checks);
            const RestoreDecision d = decideRestore(entry, facts, checks);
            QVERIFY2(d.step == c.step, c.name);
            QVERIFY2(d.reason.code == QLatin1String(c.reason), c.name);
            QVERIFY2(d.interruptRun == c.interrupt, c.name);
            QVERIFY2(d.reroll == c.reroll, c.name);
        }
    }

    void revalidateClearsOrKeepsTheBlock()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineBlock(a, { QStringLiteral("resources"), {} }, Lifecycle::Queued));
        bool fixed = false;
        f.queue.setRevalidateFunction([&fixed](const QueueEntry &) {
            return fixed ? BlockReason{} : BlockReason{ QStringLiteral("resources"), {} };
        });
        QCOMPARE(f.queue.revalidate(a, f.v()).errorCode, QStringLiteral("still_blocked"));
        QVERIFY(f.queue.find(a)->blocked.isBlocked());
        fixed = true;
        QVERIFY(f.queue.revalidate(a, f.v()).ok());
        QVERIFY(!f.queue.find(a)->blocked.isBlocked());
    }

    void aRestorationsBlockIsLiftedOnlyByTheRestorationReplayed()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue.engineBlock(a,
                                    { QStringLiteral("manifest_incomplete"), {} },
                                    Lifecycle::Queued));
        // Its generic check says nothing of a manifest: never enough.
        f.queue.setRevalidateFunction([](const QueueEntry &) { return BlockReason{}; });
        QCOMPARE(f.queue.revalidate(a, f.v()).errorCode, QStringLiteral("still_blocked"));
        QCOMPARE(f.queue.find(a)->blocked.code, QStringLiteral("manifest_incomplete"));
        // The restoration replayed, and what it decides stands.
        int replays = 0;
        bool whole = false;
        f.queue.setRestoreFunction([&](qint64 id) {
            ++replays;
            const RestoreDecision d = whole
                ? RestoreDecision{ RestoreStep::Requeue, {}, false, false }
                : RestoreDecision{ RestoreStep::Block,
                                   { QStringLiteral("manifest_incomplete"), {} },
                                   false,
                                   false };
            RestoreFacts facts;
            facts.runId = f.queue.find(id)->runId;
            facts.recipeRevision = f.queue.find(id)->recipeRevision;
            return f.queue.engineRestore(id, d, facts);
        });
        QCOMPARE(f.queue.revalidate(a, f.v()).errorCode, QStringLiteral("still_blocked"));
        whole = true;
        QVERIFY(f.queue.revalidate(a, f.v()).ok());
        QVERIFY(!f.queue.find(a)->blocked.isBlocked());
        QCOMPARE(replays, 2);
    }
};

QTEST_GUILESS_MAIN(tst_PostQueue)
#include "tst_PostQueue.moc"
