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

//! The sets of @p postId whose tool is not proven stopped, whatever settle could
//! read of them (no identity): -1 when the history cannot say. "exited" (macOS)
//! goes to @p exited: ended on its own, nothing more will ever be known of it.
int unprovenTools(PostHistoryStore &store, qint64 postId, int *exited, QString *error)
{
    QString err;
    const QStringList sets = store.artifactSetIds(postId, &err);
    int unproven = 0;
    for (const QString &setId : sets) {
        const auto set = err.isEmpty() ? store.artifactSet(setId, &err)
                                       : std::optional<PostHistoryStore::ArtifactSetRecord>();
        if (!set)
            break;
        if (set->toolState == QLatin1String("exited"))
            ++*exited;
        else if (!PostHistoryStore::toolStopProven(*set))
            ++unproven;
    }
    if (!err.isEmpty()) {
        *error = err;
        return -1;
    }
    return unproven;
}

//! Steps 1 and 2: false when the history could not be read or written, said.
bool settle(PostHistoryStore &store, qint64 postId, Outcome &out)
{
    QString error;
    // 1. The stops the supervisors proved, recorded: nothing before.
    const toolproofs::Settlement proofs = toolproofs::settle(store, postId, &error);
    out.proofsRecorded = proofs.proven;
    if (proofs.running)
        out.blocked << QStringLiteral("tool_running");
    if (proofs.unrecorded)
        out.blocked << QStringLiteral("store_failed");
    int exited = 0;
    const int unproven = error.isEmpty() ? unprovenTools(store, postId, &exited, &error) : -1;
    if (unproven > proofs.running + proofs.unrecorded)
        out.blocked << QStringLiteral("tool_unproven");
    // Nothing to wait for, and never cleaned (no proof): kept, its post with it.
    if (exited > 0)
        out.kept << QStringLiteral("tool_exited");
    if (!error.isEmpty()) {
        out.error = error;
        return false;
    }
    // 2. The sources back under their names, where their tools are proven gone.
    const sourcemoves::Settlement moves = sourcemoves::settle(store, postId, &error);
    out.sourcesRestored = moves.restored;
    if (moves.untouched)
        out.blocked << QStringLiteral("source_waiting");
    if (moves.blocked)
        out.blocked << QStringLiteral("source_blocked");
    if (moves.unrecorded)
        out.blocked << QStringLiteral("store_failed");
    if (!error.isEmpty()) {
        out.error = error;
        return false;
    }
    return true;
}

} // namespace

Outcome recover(PostHistoryStore &store, qint64 postId)
{
    Outcome out;
    const auto finish = [&out]() -> Outcome {
        out.blocked.removeDuplicates();
        return out;
    };
    if (!settle(store, postId, out))
        return finish();
    // 3. What no entry stands on and no resume needs, cleaned as proven ours;
    // never while a source of the post is still away (its staging folder may
    // be where it comes back from).
    QString error;
    const auto sets = store.cleanableSets(postId, &error);
    const auto unknown = sets ? store.setsOfUnknownRetention(postId, &error) : std::nullopt;
    if (!unknown) {
        out.error = error;
        return finish();
    }
    if (*unknown > 0) {
        out.setsKept += *unknown;
        out.kept << QStringLiteral("retention_unknown");
    }
    for (const QString &setId : *sets) {
        cleanSet(store, postId, setId, out);
        if (!out.error.isEmpty())
            return finish();
    }
    // 4. Nothing left of it out of a queue: nobody's again, its places let go.
    if (!store.releaseIfRecovered(postId, &out.released, &error))
        out.error = error;
    return finish();
}

} // namespace preparationrecovery
