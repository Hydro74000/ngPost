// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The queue manager's model (plan_queue.md §3.1, §3.5, §3.6).
//
// PostQueue owns the entries, their orders and the "post now" intent. Every
// change goes through the QueueStore first and is published in memory only
// once committed. User commands carry the QueueView they were issued from:
// a stale view is rejected, never applied to an order the user did not see.
//
// PostQueue makes no scheduling decision. QueueScheduler drives the runtimes
// and reports their progress through the engine* methods.
//
//========================================================================

#ifndef QUEUE_POSTQUEUE_H
#define QUEUE_POSTQUEUE_H

#include "queue/QueueCapabilities.h"
#include "queue/QueueEntry.h"
#include "queue/QueueStore.h"

#include <QHash>
#include <QObject>

#include <functional>

namespace queue
{

//! What a runtime must do for a command PostQueue cannot complete alone.
enum class RuntimeRequest {
    HoldInterrupt,     //!< hold an entry that is preparing or posting
    StopTransfer,      //!< remove the active entry: terminal stop
    CancelPreparation, //!< remove an entry that is preparing
    RetryFinalization,
    AbandonPlanning
};

class PostQueue : public QObject
{
    Q_OBJECT

public:
    PostQueue(QueueStore *store, const QString &sessionQueueId, QObject *parent = nullptr);

    //! Reads what the store holds for this session queue (and its deferred lot)
    //! into memory, in one consistent read. Used at start, before any command;
    //! false, the model untouched, when any part of it cannot be read.
    bool load(QString *error = nullptr);

    // --- reading ---------------------------------------------------------------
    QString sessionQueueId() const { return _sessionQueueId; }
    QList<qint64> order(Domain domain = Domain::Session, const QString &queueId = {}) const;
    QList<QueueEntry> snapshot(Domain domain = Domain::Session, const QString &queueId = {}) const;
    const QueueEntry *find(qint64 postId) const;
    QueueView view(Domain domain = Domain::Session, const QString &queueId = {}) const;
    //! Entry holding the transfer slot (posting, quiescing or finalizing), or null.
    const QueueEntry *activeEntry() const;
    const QueueEntry *entryInSlot(Slot slot) const;
    //! First session entry that may transfer next, preparing or not, or null.
    const QueueEntry *headEntry() const;
    const PostNowIntent &intent() const { return _intent; }
    bool isPaused() const { return _paused; }
    Capability capabilityOf(Action action, qint64 postId) const;

    //! Draws new random names and passwords for a duplicate (set by NgPost).
    void setRerollFunction(std::function<void(PersistedQueueOptions &)> reroll);
    //! Checks again a blocked entry; returns an empty reason when it can run.
    void setRevalidateFunction(std::function<BlockReason(const QueueEntry &)> revalidate);
    //! Replays the restoration of an entry a restoration blocked (lot C6.4):
    //! revalidating it never just clears its block. False when it could not
    //! be replayed (the history unreadable).
    void setRestoreFunction(std::function<bool(qint64 postId)> restore);
    //! What no recipe may ask for here (set by NgPost, lot C5.12): the code of
    //! a refusal, or empty. Asked before a submission, an edit or a duplicate
    //! writes anything.
    void setRecipeGuard(std::function<QString(const PersistedQueueOptions &)> guard);

    // --- user commands (plan_queue.md §3.5) ---------------------------------------
    QueueCommandResult submit(const PersistedQueueOptions &options,
                              Origin origin,
                              int tabNumber = 0);
    //! A post of the history comes back for a resume: same post, next run.
    //! @p finalizationOnly: nothing left to send (lot C6.5d), checked again,
    //! its manifest engaged, and no source place taken, in the same commit.
    QueueCommandResult enqueueExisting(qint64 postId,
                                       const PersistedQueueOptions &options,
                                       Origin origin,
                                       int tabNumber = 0,
                                       bool finalizationOnly = false);
    //! What move() would do, written nowhere: why it is refused, or where the
    //! moved posts go. A drag asks it while it hovers, its drop moves through
    //! the same rule (lot C7b.6c, design 158 Q4).
    struct MovePlan
    {
        QString error;        //!< refusal code; empty when allowed
        int index = -1;       //!< index of the first moved post in the new order
        QList<qint64> moving; //!< the posts moved, in their order
        QList<qint64> order;  //!< the order after the move
        bool changes = false; //!< false: already there
    };
    MovePlan planMove(const QList<qint64> &ids, int targetIndex, const QueueView &seen) const;
    QueueCommandResult move(const QList<qint64> &ids, int targetIndex, const QueueView &seen);
    QueueCommandResult moveToEdge(const QList<qint64> &ids, Edge edge, const QueueView &seen);
    QueueCommandResult postNext(const QList<qint64> &ids, const QueueView &seen);
    QueueCommandResult postNow(qint64 postId, const QueueView &seen, bool replaceExisting = false);
    QueueCommandResult cancelPostNow(const QString &intentId);
    QueueCommandResult setHeld(const QList<qint64> &ids, bool held, const QueueView &seen);
    //! No post of the queue deletes its sources once posted any more, at any
    //! stage. False when the history refused it: kept here, and written with
    //! the next change of each post.
    bool keepSources(QString *error = nullptr);
    QueueCommandResult edit(qint64 postId,
                            const PersistedQueueOptions &options,
                            const QueueView &seen);
    QueueCommandResult duplicate(qint64 postId, const QueueView &seen);
    QueueCommandResult remove(const QList<qint64> &ids, RemovePolicy policy, const QueueView &seen);
    QueueCommandResult revalidate(qint64 postId, const QueueView &seen);
    //! A restored lot set aside (lot C7a.3): these session entries, none
    //! running, go to the end of the "not restored" domain of this queue in
    //! one transaction; kept, never run until taken up again.
    QueueCommandResult deferEntries(const QList<qint64> &ids);
    //! A lot kept "not restored" taken up again (lot C7b.3): these entries of
    //! the domain @p seen shows, as it shows them, go to the end of this
    //! session in their order, held and blocked as they were, in one
    //! transaction; the session's pause is left as it is.
    QueueCommandResult restoreDeferred(const QList<qint64> &ids, const QueueView &seen);
    //! From now on, what was set aside stays so: the session is being cleared
    //! before an exit, and would take it along (review 227.3).
    void refuseRestores() { _refusesRestores = true; }
    QueueCommandResult retryFinalization(qint64 postId, const QueueView &seen);
    //! What "Try again" is for a blocked post: its finalization alone when
    //! everything of it is sent, else its cause looked at again.
    Action tryAgainAction(qint64 postId) const;
    QueueCommandResult tryAgain(qint64 postId, const QueueView &seen);
    QueueCommandResult abandonPlanning(qint64 postId, const QueueView &seen);
    void setPaused(bool paused);

    // --- engine side, used by QueueScheduler ---------------------------------------
    bool engineBeginPreparation(qint64 postId, const ArtifactSetRef &set);
    bool engineRecordPrepared(qint64 postId, const ArtifactSetRef &set);
    //! An activation that sent nothing and engaged no manifest (lot C5.8): back
    //! to Prepared with the same set, under a new run, checked again next time.
    bool engineReturnToPrepared(qint64 postId, const QString &runId);
    bool engineActivate(qint64 postId);
    bool engineSetLifecycle(qint64 postId, Lifecycle lifecycle, Slot slot);
    //! Blocks an entry and frees its slot; its artifacts follow keepRar.
    bool engineBlock(qint64 postId, const BlockReason &reason, Lifecycle lifecycle);
    //! A stop the runtime could not prove: blocked, but lifecycle and slot stay.
    bool engineMarkStuck(qint64 postId, const BlockReason &reason);
    //! Lifts a block of @p code the scheduler itself checked again (resources,
    //! lot C6.8); any other block stays. True when nothing had to be written.
    bool engineUnblock(qint64 postId, const QString &code);
    //! Interruption kept: interrupted run recorded, successor run attached.
    bool engineInterrupt(qint64 postId, bool manifestEngaged, bool hold, bool keepArtifacts);
    bool engineSetIntentSwitching();
    //! "Post now" switch: interrupts the old active, its transfer time kept,
    //! and, when the target is still valid (checked again by the store, lot
    //! C6.11), puts it first, all in one transaction.
    bool engineCommitSwitch(bool manifestEngaged, qint64 activeMs = 0);
    bool engineDropIntent(const QString &reason);
    //! Renamed sources are not all back in place (journal not settled), or are.
    bool engineSetSourceJournal(qint64 postId, bool unsettled);
    //! The entry leaves the queue (F3 done, or a removal completed).
    bool engineRetire(qint64 postId);
    //! F1: the result of the current run, recorded once, and the entry moved to
    //! Finalizing in the same transaction (plan_queue.md §6.2).
    bool engineRecordResult(const AttemptResult &attempt);
    //! F3 (Complete, after the NZB is published) or Abandon: the run ends, the
    //! entry leaves, its post keeps its owner until engineReleaseOwnership().
    bool engineFinishFinalization(qint64 postId, const QString &runId, FinalizationStep::Kind kind);
    //! An interruption kept for a restart: the run of @p runId ends interrupted
    //! with its transfer time, a successor run is attached.
    bool engineKeepForRestart(qint64 postId,
                              const QString &runId,
                              qint64 activeMs,
                              bool manifestEngaged,
                              bool hold,
                              bool keepArtifacts);
    //! The local work of a post out of the queue is over.
    bool engineReleaseOwnership(qint64 postId);
    //! A preparation failed: the entry leaves, its run ends failed (technical),
    //! in one transaction.
    bool engineFailPreparation(qint64 postId, PrepStep step, const QString &error);
    //! A queue taken up again (lot C6.4): @p decision applied to @p postId in one
    //! transaction, only while the history still holds @p facts; no slot is
    //! held after it. Keep writes nothing. @p applied: what was written, which
    //! is a block when a password could not be drawn again.
    bool engineRestore(qint64 postId,
                       const RestoreDecision &decision,
                       const RestoreFacts &facts,
                       RestoreDecision *applied = nullptr);
    //! Whether the intent target can still be switched to.
    bool intentTargetValid() const;

signals:
    void entryChanged(qint64 postId);
    void entryRemoved(qint64 postId);
    //! Entries taken out with no runtime of theirs: what they prepared is
    //! cleaned now (review 66d.5).
    void retired(const QList<qint64> &postIds);
    void orderChanged(const QString &queueId, queue::Domain domain);
    void intentChanged();
    void intentDropped(qint64 targetPostId, const QString &reason);
    void pausedChanged(bool paused);
    void runtimeActionRequested(qint64 postId, queue::RuntimeRequest request);
    //! Something changed that may let the scheduler start work.
    void changed();

private:
    struct OrderRef
    {
        QString queueId;
        Domain domain = Domain::Session;
    };

    static QString orderKey(const QString &queueId, Domain domain);
    OrderRef resolve(Domain domain, const QString &queueId) const;
    QString checkView(const QList<qint64> &ids, const QueueView &seen, bool checkOrder) const;
    QString checkAction(Action action, const QList<qint64> &ids) const;
    QueueFacts factsFor(const QueueEntry &entry) const;
    int firstFreeIndex(const QList<qint64> &order, const QList<qint64> &moving) const;

    //! Commits, then applies to memory and emits; false leaves memory untouched.
    bool apply(const QueueTransaction &transaction, QueueCommit *result = nullptr);
    //! A switch's target as the history held it in the switch's transaction.
    void takeSwitchTarget(qint64 postId, const QueueCommit::SwitchTarget &held);
    QueueTransaction::Order orderUpdate(const OrderRef &ref, const QList<qint64> &ids) const;
    QueueCommandResult commitOrder(const OrderRef &ref, const QList<qint64> &ids, bool dropsIntent);
    QString refusedRecipe(const PersistedQueueOptions &options) const;
    void releaseArtifacts(QueueEntry &entry, bool keepCurrent) const;
    QueueCommandResult holdOrRelease(const QList<qint64> &ids, bool held);
    //! Order updates and intent drop of entries leaving; true if the intent goes.
    bool addLeaving(QueueTransaction &tx, const QList<qint64> &ids) const;
    QueueCommandResult removeData(const QList<qint64> &ids,
                                  RemovePolicy policy,
                                  const QHash<qint64, RunOutcome> &outcomes = {});
    QString duplicateNzbPath(const QString &path) const;
    QueueCommandResult admitEntry(QueueEntry entry);
    QueueEntry newEntry(const PersistedQueueOptions &options, Origin origin, int tabNumber) const;
    bool intentTouches(const QList<qint64> &ids) const;

    QueueStore *_store;
    QString _sessionQueueId;
    QHash<qint64, QueueEntry> _entries;
    QHash<QString, QList<qint64>> _orders;
    QHash<QString, quint64> _orderRevisions;
    PostNowIntent _intent;
    bool _paused = false;
    qint64 _nextPlaceholder = -1;

    std::function<void(PersistedQueueOptions &)> _reroll;
    std::function<QString(const PersistedQueueOptions &)> _recipeGuard;
    std::function<BlockReason(const QueueEntry &)> _revalidate;
    bool _refusesRestores = false;
    std::function<bool(qint64)> _restore;
};

} // namespace queue

Q_DECLARE_METATYPE(queue::RuntimeRequest)

#endif // QUEUE_POSTQUEUE_H
