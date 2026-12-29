// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What ngPost instances that are gone left in a shared history (plan_queue.md
// §5.2, lot C6.2). Each owner the history names, ours aside, is probed by
// actually taking its lock: only an owner proven gone is claimed, its lock
// held until its queues and its journals out of any queue are this session's.
// A live owner is left alone; an owner whose lock cannot be told (permissions,
// a malformed id) is left alone and said. Owners are probed one at a time, in
// a fixed order, each lock only tried, never waited for: two ngPost starting
// together never wait on each other, and the one that loses the race claims
// nothing. The lots of all owners gone are then imported together, the
// oldest first (by their first entry), each in its own order (lot C6.6b).
//
//========================================================================

#ifndef HISTORY_ORPHANCLAIMS_H
#define HISTORY_ORPHANCLAIMS_H

#include "queue/QueueEdits.h"
#include "queue/QueueTypes.h"

#include <QString>
#include <QStringList>

class PostHistoryStore;

namespace orphanclaims
{

struct Result
{
    int queues = 0;        //!< queues taken over
    int entries = 0;       //!< their entries
    int journals = 0;      //!< posts out of any queue taken to be recovered
    int ownerless = 0;     //!< of them, those no session held
    //! Sets left by nobody's posts or ours, no entry standing on them, whose
    //! keepRar choice an earlier build did not record: kept for good, said.
    int retentionUnknown = 0;
    //! "Post now" requests their queues held: never replayed, said (66c.7).
    int abandonedIntents = 0;
    QStringList alive;     //!< owners still running: their lots are theirs
    QStringList uncertain; //!< owners whose state cannot be told: left as they are
    QString error;         //!< a claim or a read the history refused
    //! Asked for everything (lot C8d): the posts taken, in the order they are
    //! sent, and the queues left to others.
    QList<qint64> posts;
    QList<queue::QueueEditReport::Left> left;
};

//! Claims for @p store's session (its owner id) what owners proven gone left,
//! their session entries going to @p sessionDomain of @p toQueueId, then the
//! posts no session holds that are still to recover. @p lockSpace is the
//! database file as SQLite opened it (PostHistoryStore::dbPath()), kept for
//! the session: refused unless @p store opened that very name.
Result claim(PostHistoryStore &store,
             const QString &lockSpace,
             const QString &toQueueId,
             queue::Domain sessionDomain);
//! The same, asked by the user (--queue_restore, lot C8d): what was set aside
//! comes with the rest, all of it in the session list, all of it or nothing.
Result claimEverything(PostHistoryStore &store, const QString &lockSpace, const QString &toQueueId);

//! Does @p edit in the history at @p database, a file as readAllQueues() names
//! it, on the queues of owners proven gone alone (lot C8c): whole, or nothing.
//! The queues it changes are this call's while it runs, then left behind again.
//! No history is created nor migrated, no file touched, nothing posted.
queue::QueueEditReport edit(const QString &database, const queue::QueueEdit &edit);

} // namespace orphanclaims

#endif // HISTORY_ORPHANCLAIMS_H
