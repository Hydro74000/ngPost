// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "tools/PreparationRecovery.h"

#include "history/PostHistoryStore.h"
#include "tools/PreparationWorkspace.h"
#include "tools/SourceMoves.h"
#include "tools/ToolProofs.h"
#include "utils/NativeFileIdentity.h"

namespace preparationrecovery
{

namespace
{

//! Its files removed as proven ours, its folder gone: the set and its
//! reservation go. Anything else stays, and says why.
void cleanSet(PostHistoryStore &store, qint64 postId, const QString &setId, Outcome &out)
{
    QString error;
    const auto set = store.artifactSet(setId, &error);
    if (!set) {
        out.error = error;
        return;
    }
    const auto workspace = PreparationWorkspace::plan(set->plan.root, postId, set->plan.generation);
    if (!workspace) {
        out.blocked << QStringLiteral("workspace_ambiguous");
        ++out.setsKept;
        return;
    }
    switch (workspace->verify(setId, set->markerIdentityJson)) {
    case PreparationWorkspace::Status::Ambiguous:
        out.blocked << QStringLiteral("workspace_ambiguous");
        ++out.setsKept;
        return;
    case PreparationWorkspace::Status::Ours:
        if (!workspace->removeArchives(setId, set->markerIdentityJson, false, &error)) {
            out.blocked << QStringLiteral("workspace_kept");
            ++out.setsKept;
            return;
        }
        break;
    case PreparationWorkspace::Status::Missing: break;
    }
    // A staging folder still holding a source keeps the set's folder.
    if (NativeFileIdentity::probe(workspace->setDir) != NativeFileIdentity::Presence::Absent) {
        out.blocked << QStringLiteral("workspace_kept");
        ++out.setsKept;
        return;
    }
    if (store.discardArtifactSet(postId, setId, &error))
        ++out.setsCleaned;
    else
        out.error = error;
}

} // namespace

Outcome recover(PostHistoryStore &store, qint64 postId)
{
    Outcome out;
    QString error;
    // 1. The stops the supervisors proved, recorded: nothing before.
    const toolproofs::Settlement proofs = toolproofs::settle(store, postId, &error);
    out.proofsRecorded = proofs.proven;
    if (proofs.running)
        out.blocked << QStringLiteral("tool_running");
    if (proofs.unproven)
        out.blocked << QStringLiteral("tool_unproven");
    if (proofs.unrecorded)
        out.blocked << QStringLiteral("store_failed");
    // 2. The sources back under their names, where their tools are proven gone.
    const sourcemoves::Settlement moves = sourcemoves::settle(store, postId, &error);
    out.sourcesRestored = moves.restored;
    if (moves.untouched)
        out.blocked << QStringLiteral("source_waiting");
    if (moves.blocked)
        out.blocked << QStringLiteral("source_blocked");
    if (moves.unrecorded)
        out.blocked << QStringLiteral("store_failed");
    // 3. What no entry stands on and no resume needs, cleaned as proven ours.
    const auto sets = store.cleanableSets(postId, &error);
    if (!sets) {
        out.error = error;
        return out;
    }
    for (const QString &setId : *sets) {
        cleanSet(store, postId, setId, out);
        if (!out.error.isEmpty())
            return out;
    }
    // 4. Nothing left of it out of a queue: nobody's again, its places let go.
    if (!store.releaseIfRecovered(postId, &out.released, &error))
        out.error = error;
    out.blocked.removeDuplicates();
    return out;
}

} // namespace preparationrecovery
