// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What becomes of a queued post when a queue is taken up again (plan_queue.md
// §6.3, lot C6.4): decided on the facts the history holds, never on the stage
// an entry was last shown in, and applied only while those facts still hold
// (PostQueue::engineRestore). Sources and tools come first; a post already
// over leaves; a finalization waits for its own repair (C6.5); a manifest not
// whole blocks; a whole one resumes; a verified set still standing is
// Prepared again; anything else is prepared anew. An attempt is interrupted
// once, when it is replayed: never a second time.
//
//========================================================================

#ifndef QUEUE_QUEUERESTORE_H
#define QUEUE_QUEUERESTORE_H

#include "queue/QueueEntry.h"

#include <QString>
#include <QtGlobal>

namespace queue
{

//! What the history holds of a queued post, read at once: what its restoration
//! is decided on, and read again when it is applied.
struct RestoreFacts
{
    QString queueId;      //!< the queue the entry is in...
    QString restoreState; //!< ...session or deferred
    quint64 recipeRevision = 0;
    QString runId;        //!< the run the entry is tied to
    QString runState;     //!< queued, preparing, posting, settling, interrupted, terminal
    QString finalization; //!< none, nzb_pending, complete, abandoned
    bool resultRecorded = false;
    bool hasFiles = false;          //!< a transfer manifest was begun
    bool manifestComplete = false;  //!< ...and recorded whole
    bool manifestConsistent = true; //!< no file without articles, no part outside its file
    int filesRemaining = 0;         //!< files with articles still to post
    bool unsettledMoves = false;    //!< sources not all back under their names
    QString setId;                  //!< the entry's current set, if any
    QString setState;               //!< preparing, verified, invalidated, discarded
    QString setToolState;
    //! What its manifest says, files, articles and article size summed up: the
    //! geometry it was checked on.
    QString manifestPrint;
    //! The one article size its files and parts all agree on, as a resume
    //! checks it; -1 when they do not, 0 without a manifest.
    qint64 articleSize = 0;
    //! The files a resume still posts from, each as its manifest records it.
    QString neededFiles;

    bool operator==(const RestoreFacts &o) const
    {
        return queueId == o.queueId && restoreState == o.restoreState
            && recipeRevision == o.recipeRevision && runId == o.runId && runState == o.runState
            && finalization == o.finalization && resultRecorded == o.resultRecorded
            && hasFiles == o.hasFiles && manifestComplete == o.manifestComplete
            && manifestConsistent == o.manifestConsistent && filesRemaining == o.filesRemaining
            && unsettledMoves == o.unsettledMoves && setId == o.setId && setState == o.setState
            && setToolState == o.setToolState && manifestPrint == o.manifestPrint
            && articleSize == o.articleSize && neededFiles == o.neededFiles;
    }
    bool operator!=(const RestoreFacts &o) const { return !(*this == o); }
};

//! What the disk and the secrets say, found by whoever restores.
struct RestoreChecks
{
    enum class Secret {
        NotNeeded,
        Available,
        Missing
    };
    bool recoveryDone = true;           //!< its sources back, its leftovers settled
    QString recoveryBlock;              //!< source_blocked, workspace_ambiguous: blocks
    bool setIntact = false;             //!< its verified set checked on disk, all of it
    bool setAmbiguous = false;          //!< its current set's folder is not provably its own
    bool sourcesAvailable = true;       //!< what a resume still posts is there, unchanged
    bool recipeSourcesAvailable = true; //!< what a new preparation reads, unchanged
    Secret secret = Secret::NotNeeded;
};

enum class RestoreStep {
    Keep,     //!< nothing to change
    Recover,  //!< Recovering, until its sources and tools are settled
    Retire,   //!< already over: out of the queue, its result as it is
    Finalize, //!< its finalization is repaired without a transfer (lot C6.5)
    Resume,   //!< what is left of its manifest is posted, at its place
    Prepared, //!< its verified set stands: Prepared again
    Requeue,  //!< its set let go as keepRar says, prepared anew
    Block     //!< blocked, with the reason
};

struct RestoreDecision
{
    RestoreStep step = RestoreStep::Keep;
    BlockReason reason;        //!< Block
    bool interruptRun = false; //!< the cut attempt ends once, a successor is attached
    bool reroll = false;       //!< Requeue: a generated password is drawn again
};

RestoreDecision decideRestore(const QueueEntry &entry,
                              const RestoreFacts &facts,
                              const RestoreChecks &checks);

//! A block a restoration sets: revalidating it replays the restoration.
bool isRestoreBlock(const QString &code);

} // namespace queue

#endif // QUEUE_QUEUERESTORE_H
