// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What a post a session took over (OrphanClaims) left behind, put right
// (plan_queue.md §6.3, lot C6.3): the stops its tools' supervisors proved are
// recorded, then its sources are put back under their names, then the sets no
// entry stands on and no resume needs are cleaned, only once proven ours and
// as keepRar says. Nothing is touched where a tool may still write, nothing is
// let go while something remains: what cannot be done yet is said, and asked
// again later. A dead owner is no proof that its writers are gone, and macOS
// keeps its C5 limits (no proof there, so nothing renamed back nor deleted).
//
//========================================================================

#ifndef TOOLS_PREPARATIONRECOVERY_H
#define TOOLS_PREPARATIONRECOVERY_H

#include <QString>
#include <QStringList>
#include <QtGlobal>

class PostHistoryStore;

namespace preparationrecovery
{

struct Outcome
{
    int proofsRecorded = 0;
    int sourcesRestored = 0;
    int setsCleaned = 0;   //!< files removed as proven ours, the set discarded
    int setsKept = 0;      //!< left where they are (see blocked and kept)
    bool released = false; //!< out of any queue, nothing left: nobody's again
    //! Why something is left to do: tool_running, tool_unproven, source_waiting,
    //! source_blocked, workspace_ambiguous, workspace_kept, store_failed.
    QStringList blocked;
    //! Why something stays for good, nothing left to do about it:
    //! retention_unknown (an earlier build did not say what keepRar wanted),
    //! tool_exited (a tool that ended on its own where no stop was proven, macOS
    //! before 2026-12: its set is posted again by a resume, never deleted).
    QStringList kept;
    QString error; //!< the history could not be read or written
    bool done() const { return blocked.isEmpty() && error.isEmpty(); }
};

//! Recovers @p postId, a post of @p store's session; safe to run again.
Outcome recover(PostHistoryStore &store, qint64 postId);

} // namespace preparationrecovery

#endif // TOOLS_PREPARATIONRECOVERY_H
