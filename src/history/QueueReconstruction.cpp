// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>

#include "history/QueueReconstruction.h"

#include "history/PostHistoryStore.h"
#include "history/ResumePlanner.h"
#include "queue/PostQueue.h"
#include "tools/PreparationRecovery.h"
#include "tools/PreparationWorkspace.h"
#include "tools/PreparedSet.h"
#include "utils/NativeFileIdentity.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QSet>

using namespace queue;

namespace queuerestore
{

namespace
{

//! As NgPost::recursiveSize() measured it at the admission.
qint64 sizeOf(const QFileInfo &fi)
{
    if (fi.isDir()) {
        qint64 size = 4096;
        const QDir dir(fi.absoluteFilePath());
        for (const QFileInfo &sub : dir.entryInfoList(QDir::NoDotAndDotDot | QDir::AllEntries,
                                                      QDir::Name | QDir::DirsLast))
            size += sub.isDir() ? sizeOf(sub) : sub.size();
        return size;
    }
    return fi.isFile() ? fi.size() : 0;
}

//! What a folder holds that an inventory lists: as its capture, no link,
//! nothing but folders and plain files.
int listable(const QString &folder)
{
    int count = 0;
    const QStringList names = QDir(folder).entryList(QDir::AllEntries | QDir::Hidden | QDir::System
                                                     | QDir::NoDotAndDotDot);
    for (const QString &name : names) {
        const QString path = folder + QLatin1Char('/') + name;
        NativeFileIdentity entry;
        if (NativeFileIdentity::probe(path, &entry) == NativeFileIdentity::Presence::Present
            && !entry.link && (entry.directory || QFileInfo(path).isFile()))
            ++count;
    }
    return count;
}

//! Each entry of the inventory still that very one, unchanged (a folder's
//! modification time moves when anything is added to or taken from it).
bool inventoryUnchanged(const QList<PostHistoryStore::InventoryEntry> &inventory)
{
    QHash<int, int> children;
    for (const PostHistoryStore::InventoryEntry &e : inventory)
        if (e.parent >= 0)
            ++children[e.parent];
    for (const PostHistoryStore::InventoryEntry &e : inventory) {
        NativeFileIdentity now;
        const auto recorded = NativeFileIdentity::fromJson(e.identityJson);
        if (!recorded
            || NativeFileIdentity::probe(e.path, &now) != NativeFileIdentity::Presence::Present
            || now.link || now.directory != e.isDir || !now.unchanged(*recorded))
            return false;
        if (e.isDir && listable(e.path) != children.value(e.sequence))
            return false;
    }
    return true;
}

//! @p source as the admission recorded it: present, of its kind, its size
//! (a folder's measured as then) and its modification time.
bool recordedUnchanged(const PersistedSource &source)
{
    const QFileInfo info(source.path);
    if (!info.exists() || info.isDir() != source.isDir)
        return false;
    if ((source.isDir ? sizeOf(info) : info.size()) != source.sizeBytes)
        return false;
    return source.mtimeEpoch == 0 || info.lastModified().toSecsSinceEpoch() == source.mtimeEpoch;
}

//! What a new preparation reads is still what was queued: each source its
//! inventory lists (folders, sources to delete) checked entry by entry, any
//! other (a file, a link the inventory never follows) as the admission
//! recorded it.
bool recipeSourcesUnchanged(PostHistoryStore &store,
                            const QueueEntry &entry,
                            bool *unchanged,
                            QString *error)
{
    const auto inventory = store.sourceInventory(entry.postId, error);
    if (!error->isEmpty())
        return false;
    QSet<QString> listed;
    for (const PostHistoryStore::InventoryEntry &e : inventory)
        if (e.parent < 0)
            listed.insert(e.path);
    *unchanged = inventoryUnchanged(inventory);
    for (const PersistedSource &source : entry.options.sources)
        if (!listed.contains(QDir::fromNativeSeparators(source.path)) && !recordedUnchanged(source))
            *unchanged = false;
    return true;
}

//! Its manifest as the history records it: its geometry, and the files a
//! resume still posts from (sources or prepared files), as recorded.
bool manifestChecks(PostHistoryStore &store,
                    qint64 postId,
                    const std::optional<PostHistoryStore::ArtifactSetRecord> &set,
                    RestoreChecks &checks,
                    QString *error)
{
    PostHistoryStore::PostDetails details;
    if (!store.loadPostDetails(postId, &details, error))
        return false;
    const ResumePlanner::JobPlan plan = ResumePlanner::buildJobPlan(details);
    checks.sourcesAvailable = plan.unavailableSources.isEmpty() && !plan.files.isEmpty();
    if (checks.sourcesAvailable && set) {
        const QStringList paths = plan.statesByPath.keys();
        const QSet<QString> needed(paths.cbegin(), paths.cend());
        checks.sourcesAvailable = preparedset::refusal(*set, postId, [&needed](const QString &p) {
            return needed.contains(QFileInfo(p).absoluteFilePath());
        }).isEmpty();
    }
    return true;
}

//! What the disk says of the post's current set, its manifest and its sources.
bool diskChecks(PostHistoryStore &store,
                const QueueEntry &entry,
                const RestoreFacts &facts,
                RestoreChecks &checks,
                QString *error)
{
    std::optional<PostHistoryStore::ArtifactSetRecord> set;
    if (!facts.setId.isEmpty()) {
        set = store.artifactSet(facts.setId, error);
        if (!set && !error->isEmpty())
            return false;
    }
    if (set
        && (facts.setState == QLatin1String("verified")
            || facts.setState == QLatin1String("preparing"))) {
        const auto workspace = PreparationWorkspace::plan(set->plan.root,
                                                          entry.postId,
                                                          set->plan.generation);
        checks.setAmbiguous = !workspace
            || workspace->verify(set->plan.setId, set->markerIdentityJson)
                == PreparationWorkspace::Status::Ambiguous;
    }
    if (set && facts.setState == QLatin1String("verified"))
        checks.setIntact = preparedset::refusal(*set, entry.postId).isEmpty();
    if (facts.hasFiles || facts.manifestComplete)
        return manifestChecks(store, entry.postId, set, checks, error);
    return recipeSourcesUnchanged(store, entry, &checks.recipeSourcesAvailable, error);
}

bool recoveryChecks(PostHistoryStore &store,
                    qint64 postId,
                    RestoreChecks &checks,
                    EntryReport &report)
{
    const preparationrecovery::Outcome recovered = preparationrecovery::recover(store, postId);
    if (!recovered.error.isEmpty()) {
        report.error = recovered.error;
        return false;
    }
    report.recovery = recovered.blocked;
    report.kept = recovered.kept;
    report.setsCleaned += recovered.setsCleaned;
    checks.recoveryDone = recovered.done();
    for (const QString &code :
         { QStringLiteral("source_blocked"), QStringLiteral("workspace_ambiguous") })
        if (recovered.blocked.contains(code) && checks.recoveryBlock.isEmpty())
            checks.recoveryBlock = code;
    return true;
}

} // namespace

RestoreChecks::Secret entrySecret(const QueueEntry &entry)
{
    if (entry.options.passwordOrigin == PasswordOrigin::Absent)
        return RestoreChecks::Secret::NotNeeded;
    const PostingJobOptions &job = entry.options.job;
    return job.rarPass.isEmpty() && job.declaredPassword.isEmpty()
        ? RestoreChecks::Secret::Missing
        : RestoreChecks::Secret::Available;
}

namespace
{

EntryReport restoreOnce(PostQueue &queue,
                        const StoreAccess &access,
                        qint64 postId,
                        const Hooks &hooks)
{
    EntryReport report;
    report.postId = postId;
    RestoreChecks checks;
    // 1. Its sources and tools, before anything else (lot C6.3).
    bool recovered = false;
    access([&](PostHistoryStore &store) {
        recovered = recoveryChecks(store, postId, checks, report);
    });
    if (!recovered)
        return report;
    const QueueEntry *found = queue.find(postId);
    if (!found) {
        report.error = QStringLiteral("stale_run: post %1 is not queued").arg(postId);
        return report;
    }
    const QueueEntry entry = *found;
    // 2. The facts, read at once, of that very entry; 3. the disk, the secret.
    QString error;
    std::optional<RestoreFacts> facts;
    bool checked = false;
    access([&](PostHistoryStore &store) {
        facts = store.restoreFacts(postId, &error);
        checked = facts && diskChecks(store, entry, *facts, checks, &error);
    });
    if (!facts || !checked) {
        report.error = error.isEmpty() ? QStringLiteral("store_failed") : error;
        return report;
    }
    const QString domain = entry.domain == Domain::Deferred ? QStringLiteral("deferred")
                                                            : QStringLiteral("session");
    if (facts->runId != entry.runId || facts->recipeRevision != entry.recipeRevision
        || facts->queueId != entry.queueId || facts->restoreState != domain) {
        report.error = QStringLiteral("stale_facts: post %1").arg(postId);
        return report;
    }
    // A secret that cannot be told now is never taken for a missing one.
    const auto secret = hooks.secret ? hooks.secret(entry, facts->manifestComplete)
                                     : std::optional<RestoreChecks::Secret>(entrySecret(entry));
    if (!secret) {
        report.error = QStringLiteral("store_failed: the secret of post %1 cannot be told now")
                           .arg(postId);
        return report;
    }
    checks.secret = *secret;
    // 4. Decided, and applied only while those facts hold.
    RestoreDecision applied;
    if (!queue.engineRestore(postId, decideRestore(entry, *facts, checks), *facts, &applied)) {
        report.error = QStringLiteral("store_failed");
        return report;
    }
    report.step = applied.step;
    if (const QueueEntry *now = queue.find(postId))
        report.reason = now->blocked.code;
    // 5. Out of the queue: what is left of it recovered, then nobody's again.
    if (applied.step == RestoreStep::Retire)
        access([&](PostHistoryStore &store) {
            const preparationrecovery::Outcome after = preparationrecovery::recover(store, postId);
            report.recovery = after.blocked;
            report.kept << after.kept;
            report.setsCleaned += after.setsCleaned;
            report.error = after.error;
        });
    return report;
}

StoreAccess direct(PostHistoryStore &store)
{
    return [&store](const std::function<void(PostHistoryStore &)> &work) { work(store); };
}

} // namespace

EntryReport restore(PostQueue &queue, const StoreAccess &store, qint64 postId, const Hooks &hooks)
{
    EntryReport report = restoreOnce(queue, store, postId, hooks);
    // A set let go of is settled first, the entry Recovering meanwhile: asked
    // once more, it runs only once its old set is.
    const QueueEntry *now = queue.find(postId);
    if (report.error.isEmpty() && report.step == RestoreStep::Requeue && now
        && now->lifecycle == Lifecycle::Recovering) {
        const int cleaned = report.setsCleaned;
        report = restoreOnce(queue, store, postId, hooks);
        report.setsCleaned += cleaned;
    }
    return report;
}

EntryReport restore(PostQueue &queue, PostHistoryStore &store, qint64 postId, const Hooks &hooks)
{
    return restore(queue, direct(store), postId, hooks);
}

QList<EntryReport> reconstruct(PostQueue &queue, const StoreAccess &store, const Hooks &hooks)
{
    QList<EntryReport> reports;
    QList<qint64> ids = queue.order(Domain::Session);
    ids << queue.order(Domain::Deferred);
    for (qint64 postId : std::as_const(ids))
        reports << restore(queue, store, postId, hooks);
    return reports;
}

QList<EntryReport> reconstruct(PostQueue &queue, PostHistoryStore &store, const Hooks &hooks)
{
    return reconstruct(queue, direct(store), hooks);
}

} // namespace queuerestore
