// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// A queue taken up again (plan_queue.md §6.3, lot C6.4), entry by entry, the
// deferred lot included: its sources and tools recovered first (C6.3), then
// the facts the history holds read at once, then what the disk and the
// secrets say, then queue::decideRestore, applied only while those facts
// still hold (PostQueue::engineRestore). Anything the history cannot read or
// write leaves the entry as it is, and says so. Nothing here starts a
// runtime nor sends anything: the scheduler takes over afterwards (C6.6).
//
//========================================================================

#ifndef HISTORY_QUEUERECONSTRUCTION_H
#define HISTORY_QUEUERECONSTRUCTION_H

#include "queue/QueueRestore.h"

#include <QList>
#include <QString>
#include <QStringList>

#include <functional>

class PostHistoryStore;

namespace queue
{
class PostQueue;
}

namespace queuerestore
{

struct Hooks
{
    //! The secret of @p entry now (§5.3); @p resume: a transfer began, its own
    //! NZB files may give it back. Default: entrySecret().
    std::function<queue::RestoreChecks::Secret(const queue::QueueEntry &entry, bool resume)> secret;
};

struct EntryReport
{
    qint64 postId = 0;
    queue::RestoreStep step = queue::RestoreStep::Keep;
    QString reason;       //!< the block it is left with, if any
    QStringList recovery; //!< what its recovery still waits for
    int setsCleaned = 0;  //!< old sets settled with it (C6.3)
    QString error;        //!< left as it was: the history could not be read or written
};

//! The secret as @p entry holds it: needed unless its origin is absent.
queue::RestoreChecks::Secret entrySecret(const queue::QueueEntry &entry);

//! Restores @p postId, an entry of @p queue; safe to run again.
EntryReport restore(queue::PostQueue &queue,
                    PostHistoryStore &store,
                    qint64 postId,
                    const Hooks &hooks = {});

//! Every entry of the session queue, then of its deferred lot, in their order.
QList<EntryReport> reconstruct(queue::PostQueue &queue,
                               PostHistoryStore &store,
                               const Hooks &hooks = {});

} // namespace queuerestore

#endif // HISTORY_QUEUERECONSTRUCTION_H
