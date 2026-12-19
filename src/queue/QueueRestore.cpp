// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "queue/QueueRestore.h"

namespace queue
{

namespace
{

//! An attempt cut on its way, with no result: ended once, as soon as its
//! restoration is not a wait, so that nothing written later forgets it.
bool cut(const RestoreFacts &facts)
{
    return !facts.resultRecorded
        && (facts.runState == QLatin1String("preparing")
            || facts.runState == QLatin1String("posting")
            || facts.runState == QLatin1String("settling"));
}

//! Nothing of its tool to wait for. "exited" (macOS) ended on its own and
//! nothing more will ever be known of it: what it wrote is posted again, as
//! its first activation posted it, never deleted nor renamed back.
bool toolSettled(const RestoreFacts &facts)
{
    return facts.setId.isEmpty() || facts.setToolState == QLatin1String("idle")
        || facts.setToolState == QLatin1String("stopped_verified")
        || facts.setToolState == QLatin1String("exited");
}

RestoreDecision blocked(const QString &code, const RestoreFacts &facts)
{
    RestoreDecision d;
    d.step = RestoreStep::Block;
    d.reason = { code, {} };
    d.interruptRun = cut(facts);
    return d;
}

RestoreDecision step(RestoreStep s, bool interrupt = false)
{
    RestoreDecision d;
    d.step = s;
    d.interruptRun = interrupt;
    return d;
}

//! Before any transfer, a secret the post had and no longer has (§5.3).
RestoreDecision withoutSecret(const QueueEntry &entry, const RestoreFacts &facts)
{
    switch (entry.options.passwordOrigin) {
    case PasswordOrigin::Generated: {
        // Drawn again, its old archives let go: they hold the lost one.
        RestoreDecision d = step(RestoreStep::Requeue, cut(facts));
        d.reroll = true;
        return d;
    }
    case PasswordOrigin::Fixed: return blocked(QStringLiteral("password_confirm"), facts);
    default: return blocked(QStringLiteral("password_required"), facts);
    }
}

} // namespace

RestoreDecision decideRestore(const QueueEntry &entry,
                              const RestoreFacts &facts,
                              const RestoreChecks &checks)
{
    // A recipe this build cannot read stays as it is.
    if (entry.blocked.code == QLatin1String("options_unreadable"))
        return step(RestoreStep::Keep);
    // Its sources and its tools first: nothing else while they are not settled.
    if (!checks.recoveryBlock.isEmpty())
        return blocked(checks.recoveryBlock, facts);
    if (!checks.recoveryDone || facts.unsettledMoves || !toolSettled(facts))
        return step(RestoreStep::Recover);
    // Already over: it leaves, nothing replayed.
    if (facts.finalization == QLatin1String("complete")
        || facts.finalization == QLatin1String("abandoned"))
        return step(RestoreStep::Retire);
    // A manifest begun and not whole, or contradicted: never guessed at.
    const bool whole = facts.manifestComplete && facts.hasFiles && facts.manifestConsistent
        && facts.articleSize > 0;
    if (facts.finalization == QLatin1String("nzb_pending") || facts.resultRecorded)
        return step(RestoreStep::Finalize);
    if ((facts.hasFiles || facts.manifestComplete) && !whole)
        return blocked(QStringLiteral("manifest_incomplete"), facts);
    if (whole) {
        // Everything posted: a finalization, no transfer.
        if (facts.filesRemaining == 0)
            return step(RestoreStep::Finalize);
        if (!checks.sourcesAvailable)
            return blocked(QStringLiteral("sources_changed"), facts);
        // Once a transfer began, never a new password.
        if (checks.secret == RestoreChecks::Secret::Missing)
            return blocked(QStringLiteral("password_required"), facts);
        return step(RestoreStep::Resume, cut(facts));
    }
    // Before any transfer: what a new preparation reads must be what was queued.
    const bool prepared = facts.setState == QLatin1String("verified") && checks.setIntact;
    if (!prepared && !checks.recipeSourcesAvailable)
        return blocked(QStringLiteral("sources_changed"), facts);
    // Archived again, never with the archiver's defaults in place of the
    // arguments its recipe could not keep (§5.3, review 66b.2): entered again
    // first. A set that stands needs no archiver any more.
    if (!prepared && entry.options.job.doCompress
        && entry.options.omittedFields.contains(QLatin1String("rarArgs")))
        return blocked(QStringLiteral("options_reentry"), facts);
    // Drawn again, it is prepared anew: from what was queued only.
    if (checks.secret == RestoreChecks::Secret::Missing) {
        if (!checks.recipeSourcesAvailable)
            return blocked(QStringLiteral("sources_changed"), facts);
        return checks.setAmbiguous ? blocked(QStringLiteral("workspace_ambiguous"), facts)
                                   : withoutSecret(entry, facts);
    }
    // Its set stands; an activation cut before any manifest ended its attempt.
    if (prepared)
        return step(RestoreStep::Prepared,
                    cut(facts) && facts.runState != QLatin1String("preparing"));
    // Nothing begun, nothing to write.
    if (facts.setId.isEmpty() && !cut(facts) && entry.lifecycle == Lifecycle::Queued
        && !isRestoreBlock(entry.blocked.code))
        return step(RestoreStep::Keep);
    // Its set let go only once its folder is provably its own, or gone.
    if (checks.setAmbiguous)
        return blocked(QStringLiteral("workspace_ambiguous"), facts);
    return step(RestoreStep::Requeue, cut(facts));
}

bool isRestoreBlock(const QString &code)
{
    static const QStringList codes{
        QStringLiteral("manifest_incomplete"), QStringLiteral("sources_changed"),
        QStringLiteral("password_required"),   QStringLiteral("password_confirm"),
        QStringLiteral("source_blocked"),      QStringLiteral("workspace_ambiguous"),
        QStringLiteral("options_reentry")
    };
    return codes.contains(code);
}

} // namespace queue
