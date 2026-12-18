// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Durable side of the queue (plan_queue.md §5.5), as a unit of work: a
// QueueTransaction describes everything one command changes and the store
// applies it entirely or not at all. PostQueue publishes a change in memory
// only after commit() succeeded (invariant 8).
//
// The SQLite implementation (PostHistoryStoreQueue, lot C2) maps one
// transaction onto one SQL transaction. InMemoryQueueStore serves the tests
// and the internal J0 milestone.
//
//========================================================================

#ifndef QUEUE_QUEUESTORE_H
#define QUEUE_QUEUESTORE_H

#include "queue/QueueEntry.h"
#include "queue/QueueRestore.h"

#include <QHash>
#include <QList>
#include <QSet>
#include <QString>

#include <optional>

namespace queue
{

//! How the current run of an entry ends when it leaves with a known outcome.
struct RunOutcome
{
    QString result;   //!< post_runs.result: "failed", ...
    QString endCause; //!< post_runs.end_cause: "technical", ...
    QString diagnosticJson;
};

//! F1 (plan_queue.md §6.2): the durable result of one attempt, recorded once.
//! The entry stays, its run waiting for its NZB (finalization 'nzb_pending').
struct AttemptResult
{
    qint64 postId = 0;
    QString runId;
    QString result;   //!< success, partial, failed or cancelled
    QString endCause; //!< normal, user_stop or technical
    QString avgSpeed;
    qint64 activeMs = 0; //!< transfer time of this attempt, added once
    //! The attempt sent something. One that did not leaves the status of a
    //! post already sent before (a resume) as it was.
    bool transferred = true;
    //! Not sent because the history could not be read or written (lot C5.8):
    //! no result to record, the post is kept for a new attempt.
    bool storeFailed = false;
};

//! The end of a finalization: F3 once the NZB is published, or an explicit
//! abandon (facts kept, no deliverable). The entry leaves the queue; the post
//! keeps its owner until its local work is over (see releases).
struct FinalizationStep
{
    enum class Kind {
        Complete,
        Abandon
    };
    qint64 postId = 0;
    QString runId;
    Kind kind = Kind::Complete;
};

//! A "post now" switch, checked again in the store's own transaction (lot
//! C6.11): its intent must still be there, switching, or nothing is written;
//! its target goes first only if it still is what the switch saw.
struct SwitchGuard
{
    QString intentId;
    QString queueId;
    //! The run the intent interrupts: the active one's, or nothing is written.
    QString activeRunId;
    qint64 targetPostId = 0; //!< 0: the switch found its target gone already
    quint64 targetRevision = 0;
    Lifecycle targetLifecycle = Lifecycle::Prepared; //!< ready, as the switch saw it
};

struct QueueTransaction
{
    struct Order
    {
        QString queueId;
        Domain domain = Domain::Session;
        QList<qint64> ids;
        quint64 revision = 0;
    };

    //! Entries written. A post id <= 0 is a placeholder for a new admission; the
    //! store assigns the real id and the first run, and the same placeholder may
    //! appear in orders.
    QList<QueueEntry> upserts;
    //! Posts already in the history entering the queue again (a resume): the
    //! store attaches their next run.
    QList<QueueEntry> existingAdmissions;
    //! Of existingAdmissions, the finalizations only (lot C6.5d): their
    //! eligibility read again and their manifest engaged in this transaction,
    //! no source place taken.
    QSet<qint64> finalizationOnly;
    //! Entries leaving the queue (the post itself stays in the history).
    QList<qint64> removals;
    //! Of the removals, those whose prepared archives go though keepRar kept
    //! them (RemovePolicy::DiscardPreparedArchives, review 66d.5).
    QSet<qint64> discardRetained;
    //! For some of the removals: the outcome their current run ends with. A
    //! post that never transferred takes it as its status (a resume keeps its own).
    QHash<qint64, RunOutcome> outcomes;

    //! Preconditions: post id -> the run the command was issued for, owned by
    //! this session. Anything else fails the whole transaction.
    QHash<qint64, QString> expectedRuns;
    //! Preconditions: post id -> the recipe revision the command saw.
    QHash<qint64, quint64> expectedRevisions;

    //! What a transaction may not combine for one post: a renewal with its F1,
    //! its finalization or its removal, a finalization with a removal. And what
    //! every operation on a run must state. Empty when the transaction is sound.
    QString shapeError() const
    {
        QSet<qint64> renewed(renewRuns.cbegin(), renewRuns.cend());
        QSet<qint64> finished;
        for (const FinalizationStep &step : finalizations)
            finished.insert(step.postId);
        for (const AttemptResult &attempt : results)
            if (renewed.contains(attempt.postId))
                return QStringLiteral("conflicting_operations");
        for (qint64 id : removals)
            if (renewed.contains(id) || finished.contains(id))
                return QStringLiteral("conflicting_operations");
        if (finished.intersects(renewed))
            return QStringLiteral("conflicting_operations");
        for (qint64 id : restoreRetirals)
            if (renewed.contains(id) || finished.contains(id) || removals.contains(id))
                return QStringLiteral("conflicting_operations");
        for (auto it = restoreGuards.cbegin(); it != restoreGuards.cend(); ++it)
            if (!expectedRuns.contains(it.key()) || !expectedRevisions.contains(it.key()))
                return QStringLiteral("missing_precondition");
        QSet<qint64> stated = renewed + finished;
        for (const AttemptResult &attempt : results)
            stated.insert(attempt.postId);
        for (qint64 id : std::as_const(stated))
            if (!expectedRevisions.contains(id)
                || (renewed.contains(id) && !expectedRuns.contains(id)))
                return QStringLiteral("missing_precondition");
        return {};
    }
    QList<AttemptResult> results;              //!< F1
    QList<FinalizationStep> finalizations;     //!< F3 or abandon: these entries leave
    QHash<qint64, qint64> interruptedActiveMs; //!< renewRuns: time of the run kept
    QList<qint64> releases;                    //!< posts out of the queue whose local work is over
    //! Post ids whose current run ends as interrupted and gets a successor run.
    QList<qint64> renewRuns;
    //! Artifact sets kept while their groups were edited (lot C5.8): the group
    //! each file was drawn is forgotten, the transfer draws it again.
    QStringList regroupSets;
    QList<Order> orders;

    std::optional<PostNowIntent> setIntent;
    QString dropIntentId;
    //! A switch: its orders are written only if its target still holds.
    std::optional<SwitchGuard> switchGuard;

    // --- restoration of a queue taken up again (lot C6.4) ---
    //! Post id -> the facts its restoration was decided on: anything else in
    //! the history now, and nothing is written.
    QHash<qint64, RestoreFacts> restoreGuards;
    //! Entries written while their run keeps the state it has: a restored
    //! entry's lifecycle says nothing of what its run went through.
    QSet<qint64> keepRunStates;
    //! Of renewRuns, the runs cut on their way (a crash): ended interrupted
    //! for a technical cause, not kept.
    QSet<qint64> technicalRenewals;
    //! Posts whose articles caught on their way are unknown again.
    QList<qint64> normalizeArticles;
    //! Entries leaving with their run and result as they are, their owner
    //! kept for what is left to recover.
    QList<qint64> restoreRetirals;
    //! Posts whose recipe's secret this command changed (an edit): the history's
    //! password flags follow it, and only then (lot C6.4).
    QSet<qint64> secretEdits;
    //! Post id -> a generated password drawn again before any transfer (§5.3),
    //! written as the history keeps passwords. A secret: never logged.
    QHash<qint64, QString> drawnSecrets;

    bool isEmpty() const
    {
        return upserts.isEmpty() && existingAdmissions.isEmpty() && removals.isEmpty()
            && renewRuns.isEmpty() && orders.isEmpty() && !setIntent && dropIntentId.isEmpty()
            && results.isEmpty() && finalizations.isEmpty() && releases.isEmpty()
            && restoreRetirals.isEmpty() && normalizeArticles.isEmpty();
    }
};

struct QueueCommit
{
    QString error;
    //! placeholder id -> assigned post id, for admissions
    QHash<qint64, qint64> assignedIds;
    struct Run
    {
        QString runId;
        int runNo = 0;
    };
    //! post id -> run now attached to its entry (admissions, resumes and renewals)
    QHash<qint64, Run> runs;
    //! post id -> NZB destination the store chose and reserved for an
    //! admission or an edit: the one asked, or <name>_N.nzb (lot C5.9)
    QHash<qint64, QString> destinations;

    //! A switch's target went first (its orders written), or stayed behind.
    bool switchReordered = false;
    //! A guarded switch's target as the history holds it, read in the same
    //! transaction (review 68.1): memory takes it, never sends a stale copy.
    struct SwitchTarget
    {
        bool present = false; //!< still an entry of the queues
        bool held = false;
        QString blockedCode;
        Domain domain = Domain::Session;
    };
    std::optional<SwitchTarget> switchTarget;

    //! Why a failed transaction failed, when that is known (lot C5.11).
    using Refusal = CommitRefusal;
    Refusal refusal = Refusal::Other;

    bool ok() const { return error.isEmpty(); }
};

//! All a queue holds, read at once (lot C6.1): its entries, the order of each
//! domain with its revision, and its "post now" intent.
struct QueueSnapshot
{
    QList<QueueEntry> entries;
    QHash<Domain, QList<qint64>> orders;
    QHash<Domain, quint64> orderRevisions;
    std::optional<PostNowIntent> intent;
};

class QueueStore
{
public:
    virtual ~QueueStore() = default;

    virtual QueueCommit commit(const QueueTransaction &transaction) = 0;

    //! What a queue holds, in one consistent read; nothing at all when any part
    //! of it cannot be read (@p error says why): never a queue cut short.
    virtual std::optional<QueueSnapshot> loadSnapshot(const QString &queueId,
                                                      QString *error) const = 0;
};

} // namespace queue

Q_DECLARE_METATYPE(queue::AttemptResult)

#endif // QUEUE_QUEUESTORE_H
