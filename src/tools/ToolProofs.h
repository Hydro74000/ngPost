// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The stops their supervisors proved after their controller went (plan_queue.md
// lot C5.12): a crashed ngPost leaves sets whose tool the history still sees
// running. Each supervisor stops its tool's whole tree once its lifeline
// ends and writes its proof; reading that proof back, for the very
// supervision the history recorded, is what records the stop. Nothing is
// deduced from a missing process, and "exited" (macOS) is never a proof.
// Until the stop is recorded, nothing of the set is renamed back or deleted
// (sourcemoves::settle, PreparationWorkspace::removeArchives).
//
//========================================================================

#ifndef TOOLS_TOOLPROOFS_H
#define TOOLS_TOOLPROOFS_H

#include <QString>
#include <QtGlobal>

class PostHistoryStore;

namespace toolproofs
{

struct Settlement
{
    int proven = 0;     //!< proof read and recorded
    int running = 0;    //!< its supervisor still works: asked again later
    int unproven = 0;   //!< neither proof nor supervisor: left alone
    int unrecorded = 0; //!< proven, but the history refused it: asked again later
};

//! Reads the proof of each set of @p postId whose tool is not proven stopped.
Settlement settle(PostHistoryStore &store, qint64 postId, QString *error = nullptr);

} // namespace toolproofs

#endif // TOOLS_TOOLPROOFS_H
