// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Queue manager tables of the history database (schema v6, plan_queue.md
// §5.1, §5.5). A queue::QueueTransaction is applied in one SQL transaction:
// an admission creates the posts row (status 'queued'), its first run and
// its queue entry together, so a post is never half admitted.
//
// Tables filled by later lots are created now (post_source_moves,
// post_path_refs, post_artifact_sets, post_run_artifacts) so that the v6
// migration is the only one the queue manager needs.
//
//========================================================================

#include "history/PostHistoryStore.h"

#include "PostingJobOptionsCodec.h"
#include "history/PostHistorySql.h"
#include "queue/OwnerLock.h"
#include "queue/QueueStore.h"
#include "utils/PathKey.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMultiHash>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUrl>
#include <QUuid>
#include <QVariant>

#include <algorithm>
#include <filesystem>

using namespace queue;
using historysql::nullString;
using historysql::run;

namespace
{

//! Runs, queue orders, artifact sets, queue entries and the "post now" intent.
QStringList v6QueueStatements()
{
    return {
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS post_runs ("
            "run_id TEXT PRIMARY KEY NOT NULL,"
            "post_id INTEGER NOT NULL REFERENCES posts(id) ON DELETE CASCADE,"
            "run_no INTEGER NOT NULL CHECK(run_no > 0),"
            "created_at TEXT NOT NULL, started_at TEXT, finished_at TEXT,"
            "state TEXT NOT NULL CHECK(state IN ('queued','preparing','posting','settling',"
            "'interrupted','terminal')),"
            "finalization_state TEXT NOT NULL DEFAULT 'none' CHECK(finalization_state IN "
            "('none','nzb_pending','complete','abandoned')),"
            "result TEXT CHECK(result IS NULL OR result IN ('success','partial','failed',"
            "'cancelled','interrupted')),"
            "result_recorded INTEGER NOT NULL DEFAULT 0 CHECK(result_recorded IN (0,1)),"
            "end_cause TEXT CHECK(end_cause IS NULL OR end_cause IN ('normal','user_stop','keep',"
            "'technical','abandon')),"
            "active_ms INTEGER NOT NULL DEFAULT 0 CHECK(active_ms >= 0),"
            "packing_root TEXT, archive_dir TEXT, staging_dir TEXT, scratch_nzb_path TEXT,"
            "artifact_identity_json TEXT, supervision_json TEXT,"
            "UNIQUE(post_id, run_no), UNIQUE(post_id, run_id))"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_runs_post ON post_runs(post_id, run_no)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_queue_orders ("
                       "queue_id TEXT NOT NULL,"
                       "restore_state TEXT NOT NULL CHECK(restore_state IN ('session','deferred')),"
                       "order_revision INTEGER NOT NULL DEFAULT 0 CHECK(order_revision >= 0),"
                       "PRIMARY KEY(queue_id, restore_state))"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS post_artifact_sets ("
            "artifact_set_id TEXT PRIMARY KEY NOT NULL,"
            "post_id INTEGER NOT NULL REFERENCES posts(id) ON DELETE RESTRICT,"
            "created_by_run TEXT NOT NULL,"
            "generation INTEGER NOT NULL CHECK(generation > 0),"
            "recipe_revision INTEGER NOT NULL CHECK(recipe_revision >= 0),"
            "state TEXT NOT NULL CHECK(state IN "
            "('preparing','verified','invalidated','discarded')),"
            "retained INTEGER NOT NULL DEFAULT 0 CHECK(retained IN (0,1)),"
            "retention_known INTEGER NOT NULL DEFAULT 0 CHECK(retention_known IN (0,1)),"
            "root TEXT NOT NULL, archive_dir TEXT, staging_dir TEXT, marker_identity_json TEXT,"
            "supervision TEXT, tool_state TEXT NOT NULL DEFAULT 'idle' CHECK(tool_state IN "
            "('idle','starting','running','quiescing','stopped_verified','unproven','exited')),"
            "tool_identity_json TEXT,"
            "bytes INTEGER NOT NULL DEFAULT 0 CHECK(bytes >= 0),"
            "created_at TEXT NOT NULL,"
            "UNIQUE(post_id, generation), UNIQUE(post_id, artifact_set_id),"
            "FOREIGN KEY(post_id, created_by_run) REFERENCES post_runs(post_id, run_id) "
            "ON DELETE RESTRICT)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_artifact_sets_budget ON "
                       "post_artifact_sets(root, state)"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS post_queue ("
            "post_id INTEGER PRIMARY KEY REFERENCES posts(id) ON DELETE CASCADE,"
            "queue_id TEXT NOT NULL,"
            "restore_state TEXT NOT NULL DEFAULT 'session' CHECK(restore_state IN "
            "('session','deferred')),"
            "run_id TEXT NOT NULL,"
            "position INTEGER NOT NULL CHECK(position >= 0),"
            "recipe_revision INTEGER NOT NULL DEFAULT 0 CHECK(recipe_revision >= 0),"
            "origin TEXT NOT NULL CHECK(origin IN ('quick','auto','cli','resume','drop')),"
            "tab_number INTEGER CHECK(tab_number IS NULL OR tab_number > 0),"
            "held INTEGER NOT NULL DEFAULT 0 CHECK(held IN (0,1)),"
            "blocked_reason TEXT, blocked_params_json TEXT,"
            "stage TEXT NOT NULL CHECK(stage IN ('queued','preparing','prepared','posting',"
            "'quiescing','finalizing','recovering')),"
            "current_artifact_set_id TEXT,"
            "source_bytes INTEGER NOT NULL DEFAULT 0 CHECK(source_bytes >= 0),"
            "restore_failures INTEGER NOT NULL DEFAULT 0 CHECK(restore_failures >= 0),"
            "options_json TEXT NOT NULL, enqueued_at TEXT NOT NULL, updated_at TEXT NOT NULL,"
            "FOREIGN KEY(queue_id, restore_state) REFERENCES post_queue_orders(queue_id, "
            "restore_state),"
            "FOREIGN KEY(post_id, run_id) REFERENCES post_runs(post_id, run_id),"
            "FOREIGN KEY(post_id, current_artifact_set_id) "
            "REFERENCES post_artifact_sets(post_id, artifact_set_id))"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS post_queue_position "
                       "ON post_queue(queue_id, restore_state, position, post_id)"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS post_queue_intents ("
            "intent_id TEXT PRIMARY KEY NOT NULL,"
            "queue_id TEXT NOT NULL UNIQUE,"
            "target_post_id INTEGER NOT NULL REFERENCES post_queue(post_id) ON DELETE CASCADE,"
            "target_recipe_revision INTEGER NOT NULL CHECK(target_recipe_revision >= 0),"
            "active_run_id TEXT NOT NULL REFERENCES post_runs(run_id),"
            "state TEXT NOT NULL CHECK(state IN ('pending','switching')),"
            "created_at TEXT NOT NULL)"),
    };
}

//! Artifact contents, staged source moves and path references.
QStringList v6ArtifactStatements()
{
    return {
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS post_run_artifacts ("
            "artifact_set_id TEXT NOT NULL REFERENCES post_artifact_sets(artifact_set_id) "
            "ON DELETE CASCADE,"
            "sequence INTEGER NOT NULL CHECK(sequence >= 0),"
            "path TEXT NOT NULL, size INTEGER NOT NULL CHECK(size >= 0), mtime TEXT NOT NULL,"
            "native_identity_json TEXT NOT NULL,"
            "role TEXT NOT NULL CHECK(role IN ('archive','par2','nfo','staged_source','source')),"
            "publish INTEGER NOT NULL CHECK(publish IN (0,1)), groups TEXT,"
            "PRIMARY KEY(artifact_set_id, sequence))"),
        QStringLiteral(
            "CREATE TABLE IF NOT EXISTS post_source_moves ("
            "post_id INTEGER NOT NULL REFERENCES posts(id) ON DELETE RESTRICT,"
            "run_id TEXT NOT NULL, artifact_set_id TEXT,"
            "sequence INTEGER NOT NULL CHECK(sequence >= 0),"
            "source_path TEXT NOT NULL, staged_path TEXT NOT NULL,"
            "native_identity_json TEXT NOT NULL,"
            "state TEXT NOT NULL CHECK(state IN ('planned','moved','restored','blocked')),"
            "PRIMARY KEY(run_id, sequence),"
            "FOREIGN KEY(post_id, run_id) REFERENCES post_runs(post_id, run_id) ON DELETE RESTRICT,"
            "FOREIGN KEY(post_id, artifact_set_id) REFERENCES post_artifact_sets(post_id, "
            "artifact_set_id) "
            "ON DELETE RESTRICT)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_source_moves_recovery ON "
                       "post_source_moves(post_id, state)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_path_refs ("
                       "id INTEGER PRIMARY KEY,"
                       "post_id INTEGER NOT NULL REFERENCES posts(id) ON DELETE CASCADE,"
                       "run_id TEXT,"
                       "role TEXT NOT NULL CHECK(role IN ('source','nzb','workspace','metadata',"
                       "'postinfo')),"
                       "path_key TEXT NOT NULL,"
                       "scope TEXT NOT NULL CHECK(scope IN ('exact','tree')),"
                       "access TEXT NOT NULL CHECK(access IN ('read','destructive','write')),"
                       "native_identity_json TEXT, released_at TEXT,"
                       "FOREIGN KEY(post_id, run_id) REFERENCES post_runs(post_id, run_id) ON "
                       "DELETE CASCADE)"),
        QStringLiteral(
            "CREATE UNIQUE INDEX IF NOT EXISTS post_path_refs_live_nzb ON post_path_refs(path_key) "
            "WHERE role='nzb' AND released_at IS NULL"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS post_path_refs_source ON post_path_refs(role, "
                       "path_key, released_at)"),
        // Lot C5.11: what a post deleting its sources may delete, each entry
        // as it was when the post was queued (never the proof made at cleanup).
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_source_inventory ("
                       "post_id INTEGER NOT NULL REFERENCES posts(id) ON DELETE CASCADE,"
                       "sequence INTEGER NOT NULL CHECK(sequence >= 0),"
                       "parent_sequence INTEGER,"
                       "path TEXT NOT NULL,"
                       "is_dir INTEGER NOT NULL CHECK(is_dir IN (0,1)),"
                       "native_identity_json TEXT NOT NULL,"
                       "PRIMARY KEY(post_id, sequence))"),
    };
}

const QStringList &v6Statements()
{
    // Schema retained with Codex (revue_queue/echanges/06_codex_arbitrage_c2c3.md).
    static const QStringList statements = v6QueueStatements() + v6ArtifactStatements();
    return statements;
}

bool hasColumn(QSqlDatabase &db, const QString &table, const QString &column, QString *error)
{
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table))) {
        if (error)
            *error = q.lastError().text();
        return false;
    }
    while (q.next())
        if (q.value(1).toString() == column)
            return true;
    return false;
}

QString restoreState(Domain domain)
{
    return domain == Domain::Deferred ? QStringLiteral("deferred") : QStringLiteral("session");
}

//! post_runs.state for @p entry. A preparation being stopped transferred
//! nothing: it is still a preparation, cancelled if it leaves.
QString runState(const QueueEntry &entry)
{
    switch (entry.lifecycle) {
    case Lifecycle::Queued: return QStringLiteral("queued");
    case Lifecycle::Preparing:
    case Lifecycle::Prepared: return QStringLiteral("preparing");
    case Lifecycle::Posting: return QStringLiteral("posting");
    case Lifecycle::Quiescing:
        return entry.slot == Slot::Preparation ? QStringLiteral("preparing")
                                               : QStringLiteral("settling");
    case Lifecycle::Finalizing:
    case Lifecycle::Recovering: return QStringLiteral("settling");
    }
    return QStringLiteral("queued");
}

QString blockedParams(const BlockReason &reason)
{
    if (!reason.isBlocked() || reason.params.isEmpty())
        return {};
    return QString::fromUtf8(
        QJsonDocument(QJsonObject::fromVariantMap(reason.params)).toJson(QJsonDocument::Compact));
}

//! The parent row an entry's (queue, domain) refers to.
bool ensureOrderRow(QSqlDatabase &db, const QString &queueId, Domain domain, QString *error)
{
    return run(db,
               QStringLiteral("INSERT OR IGNORE INTO post_queue_orders(queue_id, restore_state, "
                              "order_revision) VALUES(?, ?, 0)"),
               { queueId, restoreState(domain) },
               error);
}

} // namespace

// --- schema --------------------------------------------------------------------------------

bool PostHistoryStore::_migrateToV6(QSqlDatabase &db, QString *error)
{
    for (const QString &sql : v6Statements())
        if (!run(db, sql, {}, error))
            return false;
    struct Column
    {
        const char *table = nullptr;
        const char *name = nullptr;
        const char *ddl = nullptr;
        const char *then = nullptr; //!< run once, right after the column is added
    };
    static const Column columns[] = {
        { "posts", "owner_id", "ALTER TABLE posts ADD COLUMN owner_id TEXT" },
        // Set by a newer ngPost on a post that depends on what an older one
        // does not know; never written here (docs/history-schema-evolution.md).
        { "posts", "min_schema", "ALTER TABLE posts ADD COLUMN min_schema INTEGER" },
        { "post_info", "current_run_id", "ALTER TABLE post_info ADD COLUMN current_run_id TEXT" },
        { "post_info",
          "transfer_manifest_complete",
          "ALTER TABLE post_info ADD COLUMN transfer_manifest_complete INTEGER NOT NULL DEFAULT 0 "
          "CHECK(transfer_manifest_complete IN (0, 1))" },
        // Lot C6.4: how many files a manifest was engaged with, so that one
        // gone from it is never taken for a whole manifest.
        { "post_info",
          "transfer_manifest_files",
          "ALTER TABLE post_info ADD COLUMN transfer_manifest_files INTEGER CHECK("
          "transfer_manifest_files IS NULL OR transfer_manifest_files >= 0)",
          // Known only once a post ended; never counted from rows that may be short.
          "UPDATE post_info SET transfer_manifest_files=(SELECT NULLIF(nb_files, 0) FROM posts "
          "WHERE id=post_info.post_id) WHERE transfer_manifest_complete=1" },
        // Lot C5: how the tools of a set are supervised (databases of earlier builds).
        { "post_artifact_sets",
          "supervision",
          "ALTER TABLE post_artifact_sets ADD COLUMN supervision TEXT" },
        { "post_artifact_sets",
          "tool_state",
          "ALTER TABLE post_artifact_sets ADD COLUMN tool_state TEXT NOT NULL DEFAULT 'idle' "
          "CHECK(tool_state IN ('idle','starting','running','quiescing','stopped_verified',"
          "'unproven','exited'))" },
        { "post_artifact_sets",
          "tool_identity_json",
          "ALTER TABLE post_artifact_sets ADD COLUMN tool_identity_json TEXT" },
        // Lot C6.2: whether `retained` says what keepRar wants of the set; never
        // known for a set an earlier build wrote, whose archives then stay.
        // Earlier builds wrote `retained` rightly for a set let go of and kept;
        // one not kept may have lost keepRar at a resume: unknown, it stays.
        { "post_artifact_sets",
          "retention_known",
          "ALTER TABLE post_artifact_sets ADD COLUMN retention_known INTEGER NOT NULL DEFAULT 0 "
          "CHECK(retention_known IN (0,1))",
          "UPDATE post_artifact_sets SET retention_known=1 WHERE state='invalidated' AND "
          "retained=1" },
        // Lot C5.9c: the NZB a post last wrote, to know it again at its next publication.
        { "post_info",
          "nzb_publication_json",
          "ALTER TABLE post_info ADD COLUMN nzb_publication_json TEXT" },
        // Lot C5.10: what a run wrote before its first article, to read its secret back.
        { "post_runs", "head_path", "ALTER TABLE post_runs ADD COLUMN head_path TEXT" },
        { "post_runs",
          "head_identity_json",
          "ALTER TABLE post_runs ADD COLUMN head_identity_json TEXT" },
        { "post_runs",
          "scratch_identity_json",
          "ALTER TABLE post_runs ADD COLUMN scratch_identity_json TEXT" },
        // Lot C5.9e: the prepared set a workspace reference belongs to, let go with it.
        { "post_path_refs",
          "artifact_set_id",
          "ALTER TABLE post_path_refs ADD COLUMN artifact_set_id TEXT" },
    };
    for (const Column &c : columns) {
        QString columnError;
        const bool present = hasColumn(db,
                                       QLatin1String(c.table),
                                       QLatin1String(c.name),
                                       &columnError);
        if (!columnError.isEmpty()) {
            if (error)
                *error = columnError;
            return false;
        }
        if (!present
            && (!run(db, QLatin1String(c.ddl), {}, error)
                || (c.then && !run(db, QLatin1String(c.then), {}, error))))
            return false;
    }
    _widenToolStates(db);
    _widenArtifactRoles(db);
    _widenPathRoles(db);
    // min_schema: the few posts a newer ngPost left, found without a scan by
    // the guards every row change runs.
    for (const char *index :
         { "CREATE INDEX IF NOT EXISTS idx_posts_owner ON posts(owner_id)",
           "CREATE INDEX IF NOT EXISTS idx_posts_min_schema ON posts(min_schema)" })
        if (!run(db, QLatin1String(index), {}, error))
            return false;
    return true;
}

//! Lot C5.5 adds 'exited' to the tool states. A database written by an
//! earlier build of this unreleased schema has a CHECK without it, which
//! every row satisfies with the wider one: its text is widened in place
//! (SQLite's documented procedure for changing a CHECK constraint; a rebuild
//! would fire the foreign key actions of the tables pointing at this one).
//! Should SQLite refuse it (defensive mode), the narrower CHECK stays: only
//! a supervision without proof ("unavailable", macOS before 2026-12) writes 'exited'.
void PostHistoryStore::_widenToolStates(QSqlDatabase &db)
{
    _widenCheck(db,
                QStringLiteral("post_artifact_sets"),
                QStringLiteral("'stopped_verified','unproven'"),
                QStringLiteral("'exited'"));
}

//! Lot C5.8 adds 'source' to the artifact roles (originals a PAR2 alone
//! publishes): widened in place as above.
void PostHistoryStore::_widenArtifactRoles(QSqlDatabase &db)
{
    _widenCheck(db,
                QStringLiteral("post_run_artifacts"),
                QStringLiteral("'nfo','staged_source'"),
                QStringLiteral("'source'"));
}

//! Lot C5.9d tells a post's info file ('postinfo') from the NFO next to its
//! NZB ('metadata'): one post may never put both at one place. Widened in
//! place as above; refused, a post info file is simply not reserved.
void PostHistoryStore::_widenPathRoles(QSqlDatabase &db)
{
    _widenCheck(db,
                QStringLiteral("post_path_refs"),
                QStringLiteral("'workspace','metadata'"),
                QStringLiteral("'postinfo'"));
}

//! Adds @p added after @p anchor in the CHECK of @p table, once.
void PostHistoryStore::_widenCheck(QSqlDatabase &db,
                                   const QString &table,
                                   const QString &anchor,
                                   const QString &added)
{
    QSqlQuery ddl(db);
    ddl.prepare(QStringLiteral("SELECT sql FROM sqlite_master WHERE type='table' AND name=?"));
    ddl.addBindValue(table);
    if (!ddl.exec() || !ddl.next())
        return;
    const QString narrow = ddl.value(0).toString();
    if (narrow.contains(added) || !narrow.contains(anchor))
        return;
    QString wide = narrow;
    wide.replace(anchor, anchor + QLatin1Char(',') + added);
    ddl.finish();
    QSqlQuery version(db);
    if (!version.exec(QStringLiteral("PRAGMA schema_version")) || !version.next())
        return;
    const qint64 next = version.value(0).toLongLong() + 1;
    version.finish();
    QString ignored;
    if (run(db, QStringLiteral("PRAGMA writable_schema=ON"), {}, &ignored)) {
        if (run(db,
                QStringLiteral("UPDATE sqlite_master SET sql=? WHERE type='table' AND name=?"),
                { wide, table },
                &ignored))
            run(db, QStringLiteral("PRAGMA schema_version=%1").arg(next), {}, &ignored);
        run(db, QStringLiteral("PRAGMA writable_schema=OFF"), {}, &ignored);
    }
}

// --- transactions --------------------------------------------------------------------------

QueueCommit PostHistoryStore::commitQueueTransaction(const QueueTransaction &transaction)
{
    // A write from its first statement: an admission reads the places taken
    // and takes its own in one go, no other process in between (lot C5.9).
    QueueCommit result;
    QString error;
    QueueCommit::Refusal refusal = QueueCommit::Refusal::Other;
    bool busy = false;
    const bool done = _immediateTransaction([&](QSqlDatabase &db, QString *err, bool *) {
        result = QueueCommit{};
        _refused = QueueCommit::Refusal::Other;
        if (_applyQueueTransaction(db, transaction, result))
            return true;
        refusal = _refused;
        *err = result.error.isEmpty() ? QStringLiteral("queue_transaction_failed") : result.error;
        return false;
    }, &error, &busy);
    if (!done) {
        result = QueueCommit{};
        result.error = error.isEmpty() ? QStringLiteral("queue_transaction_failed") : error;
        result.refusal = busy ? QueueCommit::Refusal::Busy : refusal;
    }
    return result;
}

bool PostHistoryStore::_applyQueueTransaction(QSqlDatabase &db,
                                              const QueueTransaction &transaction,
                                              QueueCommit &result)
{
    if (!_checkPreconditions(db, transaction, &result.error))
        return false;
    bool reorder = true;
    if (transaction.switchGuard
        && !_checkSwitch(db, *transaction.switchGuard, &reorder, &result.error, &result))
        return false;
    result.switchReordered = transaction.switchGuard && reorder;
    for (qint64 postId : transaction.normalizeArticles)
        if (!_normalizeCaughtArticles(db, postId, &result.error))
            return false;
    for (QueueEntry entry : transaction.upserts) {
        if (entry.postId <= 0) {
            const qint64 placeholder = entry.postId;
            if (!_admitQueueEntry(db, entry, &result.error))
                return false;
            result.assignedIds.insert(placeholder, entry.postId);
            result.runs.insert(entry.postId, { entry.runId, entry.runNo });
            result.destinations.insert(entry.postId, entry.options.job.nzbFilePath);
            continue;
        }
        QList<PathRef> places;
        bool chosen = false;
        // An edit that names its sources again checks them as an admission
        // does, the history held (lot C7a.7a; nothing to check otherwise).
        if (!_sourcesAsAdmitted(entry.options, &result.error)
            || !_settleDestination(db, entry, &places, &chosen, &result.error)
            || !_writeQueueEntry(db,
                                 entry,
                                 false,
                                 &result.error,
                                 !transaction.keepRunStates.contains(entry.postId))
            || (transaction.secretEdits.contains(entry.postId)
                && !_mirrorPassword(db, entry, &result.error))
            || (!places.isEmpty()
                && !_reservePathsIn(db, entry.postId, entry.runId, places, &result.error)))
            return false;
        if (chosen)
            result.destinations.insert(entry.postId, entry.options.job.nzbFilePath);
    }
    for (auto it = transaction.drawnSecrets.cbegin(); it != transaction.drawnSecrets.cend(); ++it)
        if (!_recordDrawnSecret(db, it.key(), it.value(), &result.error))
            return false;
    for (QueueEntry entry : transaction.existingAdmissions) {
        if (!_admitExistingQueueEntry(db,
                                      entry,
                                      &result.error,
                                      transaction.finalizationOnly.contains(entry.postId)))
            return false;
        result.runs.insert(entry.postId, { entry.runId, entry.runNo });
    }
    for (const AttemptResult &attempt : transaction.results)
        if (!_recordAttemptResult(db, attempt, &result.error))
            return false;
    for (const QString &setId : transaction.regroupSets)
        if (!run(db,
                 QStringLiteral(
                     "UPDATE post_run_artifacts SET groups=NULL WHERE artifact_set_id=?"),
                 { setId },
                 &result.error))
            return false;
    for (qint64 postId : transaction.renewRuns) {
        QueueCommit::Run renewed;
        if (!_renewQueueRun(db,
                            postId,
                            transaction.interruptedActiveMs.value(postId),
                            &renewed.runId,
                            &renewed.runNo,
                            &result.error,
                            transaction.technicalRenewals.contains(postId)))
            return false;
        result.runs.insert(postId, renewed);
    }
    for (qint64 postId : transaction.removals) {
        const auto outcome = transaction.outcomes.constFind(postId);
        if (outcome != transaction.outcomes.cend()
            && !_recordRunOutcome(db, postId, *outcome, &result.error))
            return false;
        if (!_retireQueueEntry(db,
                               postId,
                               &result.error,
                               transaction.discardRetained.contains(postId)))
            return false;
    }
    for (qint64 postId : transaction.restoreRetirals)
        if (!_retireRestoredEntry(db, postId, &result.error))
            return false;
    for (const FinalizationStep &step : transaction.finalizations)
        if (!_finishQueuedRun(db, step, &result.error))
            return false;
    // A switch whose target no longer holds keeps the old active first.
    if ((!transaction.switchGuard || reorder) && !_writeQueueOrders(db, transaction, result))
        return false;
    for (qint64 postId : transaction.releases)
        if (!_releaseQueuedPost(db, postId, &result.error))
            return false;
    return _writeQueueIntent(db, transaction, &result.error);
}

bool PostHistoryStore::_writeQueueOrders(QSqlDatabase &db,
                                         const QueueTransaction &transaction,
                                         QueueCommit &result)
{
    for (const QueueTransaction::Order &order : transaction.orders) {
        QList<qint64> ids;
        for (qint64 id : order.ids)
            ids << result.assignedIds.value(id, id);
        if (!_writeQueueOrder(db, order.queueId, order.domain, ids, order.revision, &result.error))
            return false;
    }
    return true;
}

//! Every operation on a run states the run it was issued for: F1, F3 and
//! abandon by their own (post, run), a renewal through expectedRuns. A recipe
//! revision, when given, must still be the stored one.
bool PostHistoryStore::_checkPreconditions(QSqlDatabase &db,
                                           const QueueTransaction &transaction,
                                           QString *error)
{
    const QString shape = transaction.shapeError();
    if (!shape.isEmpty()) {
        if (error)
            *error = shape;
        return false;
    }
    for (auto it = transaction.expectedRuns.cbegin(); it != transaction.expectedRuns.cend(); ++it)
        if (!_checkQueuedRun(db, it.key(), it.value(), error))
            return false;
    for (const AttemptResult &attempt : transaction.results)
        if (!_checkQueuedRun(db, attempt.postId, attempt.runId, error))
            return false;
    for (const FinalizationStep &step : transaction.finalizations)
        if (!_checkQueuedRun(db, step.postId, step.runId, error))
            return false;
    for (auto it = transaction.expectedRevisions.cbegin();
         it != transaction.expectedRevisions.cend();
         ++it) {
        QSqlQuery q(db);
        q.prepare(QStringLiteral("SELECT recipe_revision FROM post_queue WHERE post_id=?"));
        q.addBindValue(it.key());
        if (!q.exec() || !q.next() || q.value(0).toULongLong() != it.value()) {
            if (error)
                *error = QStringLiteral("stale_revision: post %1").arg(it.key());
            return false;
        }
    }
    return _checkRestoreGuards(db, transaction, error);
}

bool PostHistoryStore::_checkSwitch(QSqlDatabase &db,
                                    const SwitchGuard &guard,
                                    bool *reorder,
                                    QString *error,
                                    QueueCommit *commit)
{
    *reorder = false;
    QSqlQuery intent(db);
    // The intent of this queue, switching, about the run being interrupted
    // (review 66c.5): anything else is not this switch's.
    intent.prepare(QStringLiteral("SELECT target_post_id, target_recipe_revision FROM "
                                  "post_queue_intents WHERE intent_id=? AND queue_id=? AND "
                                  "state='switching' AND active_run_id=?"));
    intent.addBindValue(guard.intentId);
    intent.addBindValue(guard.queueId);
    intent.addBindValue(guard.activeRunId);
    if (!intent.exec()) {
        _setQueryError(error, intent);
        return false;
    }
    if (!intent.next()) {
        if (error)
            *error = QStringLiteral("intent_gone: %1").arg(guard.intentId);
        return false;
    }
    const qint64 target = intent.value(0).toLongLong();
    const quint64 revision = static_cast<quint64>(intent.value(1).toLongLong());
    if (guard.targetPostId == 0)
        return true; // kept first: the old active
    // The target as the history holds it, not as memory says: told back
    // whatever is decided, so that memory never keeps a stale copy (68.1).
    QSqlQuery entry(db);
    entry.prepare(QStringLiteral("SELECT queue_id, restore_state, held, blocked_reason, "
                                 "recipe_revision, stage FROM post_queue WHERE post_id=?"));
    entry.addBindValue(guard.targetPostId);
    if (!entry.exec()) {
        _setQueryError(error, entry);
        return false;
    }
    QueueCommit::SwitchTarget held;
    if (entry.next()) {
        held.present = true;
        held.held = entry.value(2).toInt() != 0;
        held.blockedCode = entry.value(3).toString();
        held.domain = entry.value(1).toString() == QLatin1String("deferred") ? Domain::Deferred
                                                                             : Domain::Session;
    }
    if (commit)
        commit->switchTarget = held;
    if (!held.present || target != guard.targetPostId || revision != guard.targetRevision)
        return true; // kept first: the old active
    *reorder = entry.value(0).toString() == guard.queueId
        && entry.value(1).toString() == QLatin1String("session") && !held.held
        && held.blockedCode.isEmpty()
        && static_cast<quint64>(entry.value(4).toLongLong()) == guard.targetRevision
        && entry.value(5).toString() == lifecycleName(guard.targetLifecycle);
    return true;
}

bool PostHistoryStore::setRunScratchNzb(const QString &runId,
                                        const QString &path,
                                        const QString &identityJson,
                                        QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    int rows = 0;
    if (!run(db,
             QStringLiteral(
                 "UPDATE post_runs SET scratch_nzb_path=?, scratch_identity_json=? WHERE run_id=?"),
             { path, identityJson.isEmpty() ? nullString() : QVariant(identityJson), runId },
             error,
             &rows))
        return false;
    if (rows != 1) {
        if (error)
            *error = QStringLiteral("unknown run %1").arg(runId);
        return false;
    }
    return true;
}

bool PostHistoryStore::recordRunHeader(qint64 postId, const RunHeader &header, QString *error)
{
    if (header.runId.isEmpty() || header.headPath.isEmpty() || header.headIdentityJson.isEmpty()) {
        if (error)
            *error = QStringLiteral("run_header_incomplete");
        return false;
    }
    return _preparationWrite([&](QSqlDatabase &db, QString *err) {
        int rows = 0;
        if (!_checkQueuedRun(db, postId, header.runId, err)
            || !run(db,
                    QStringLiteral("UPDATE post_runs SET head_path=?, head_identity_json=?, "
                                   "scratch_nzb_path=?, scratch_identity_json=? WHERE run_id=? AND "
                                   "post_id=?"),
                    { header.headPath,
                      header.headIdentityJson,
                      header.scratchPath.isEmpty() ? nullString() : QVariant(header.scratchPath),
                      header.scratchIdentityJson.isEmpty() ? nullString()
                                                           : QVariant(header.scratchIdentityJson),
                      header.runId,
                      postId },
                    err,
                    &rows))
            return false;
        if (rows != 1 && err)
            *err = QStringLiteral("unknown run %1").arg(header.runId);
        return rows == 1;
    }, error);
}

QList<PostHistoryStore::RunHeader> PostHistoryStore::runHeaders(qint64 postId, QString *error)
{
    QList<RunHeader> headers;
    if (!initialize(error))
        return headers;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT run_id, head_path, head_identity_json, "
                             "COALESCE(scratch_nzb_path, ''), COALESCE(scratch_identity_json, '') "
                             "FROM post_runs WHERE post_id=? AND head_path IS NOT NULL ORDER BY "
                             "run_no DESC"));
    q.addBindValue(postId);
    if (!q.exec()) {
        _setQueryError(error, q);
        return headers;
    }
    while (q.next())
        headers << RunHeader{ q.value(0).toString(),
                              q.value(1).toString(),
                              q.value(2).toString(),
                              q.value(3).toString(),
                              q.value(4).toString() };
    // Cut short: what was read is kept, and said to be partial.
    if (q.lastError().isValid())
        _setQueryError(error, q);
    return headers;
}

QList<PostHistoryStore::RunHeader> PostHistoryStore::runScratches(qint64 postId, QString *error)
{
    QList<RunHeader> scratches;
    if (!initialize(error))
        return scratches;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT run_id, scratch_nzb_path, scratch_identity_json FROM "
                             "post_runs WHERE post_id=? AND scratch_nzb_path IS NOT NULL AND "
                             "scratch_identity_json IS NOT NULL ORDER BY run_no DESC"));
    q.addBindValue(postId);
    if (!q.exec()) {
        _setQueryError(error, q);
        return scratches;
    }
    while (q.next()) {
        RunHeader scratch;
        scratch.runId = q.value(0).toString();
        scratch.scratchPath = q.value(1).toString();
        scratch.scratchIdentityJson = q.value(2).toString();
        scratches << scratch;
    }
    if (q.lastError().isValid())
        _setQueryError(error, q);
    return scratches;
}

bool PostHistoryStore::markTransferManifestComplete(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    return run(db,
               QStringLiteral("INSERT OR IGNORE INTO post_info(post_id) VALUES(?)"),
               { postId },
               error)
        && run(db,
               // Counted once, when first engaged: a resume starting again never
               // counts the rows left (lot C6.4).
               QStringLiteral("UPDATE post_info SET transfer_manifest_complete=1, "
                              "transfer_manifest_files=COALESCE(transfer_manifest_files, (SELECT "
                              "NULLIF(nb_files, 0) FROM posts WHERE id=?), CASE WHEN "
                              "transfer_manifest_complete=0 THEN (SELECT COUNT(*) FROM post_files "
                              "WHERE post_id=?) END) WHERE post_id=?"),
               { postId, postId, postId },
               error);
}

//! A command issued for (post, run) applies only while that run is still the
//! one of the entry, and the post still this session's.
bool PostHistoryStore::_checkQueuedRun(QSqlDatabase &db,
                                       qint64 postId,
                                       const QString &runId,
                                       QString *error)
{
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT q.run_id, p.owner_id FROM post_queue q JOIN posts p ON "
                             "p.id = q.post_id WHERE q.post_id=?"));
    q.addBindValue(postId);
    if (!q.exec() || !q.next()) {
        if (error)
            *error = QStringLiteral("stale_run: post %1 is not queued").arg(postId);
        return false;
    }
    if (q.value(0).toString() != runId) {
        if (error)
            *error = QStringLiteral("stale_run: post %1 moved on to another run").arg(postId);
        return false;
    }
    if (!_ownerId.isEmpty() && q.value(1).toString() != _ownerId) {
        if (error)
            *error = QStringLiteral("not_owner: post %1 belongs to another session").arg(postId);
        return false;
    }
    return true;
}

//! F1. Recorded once: the same result again changes nothing (an acknowledgement
//! repeated after a lost answer), a different one is refused.
bool PostHistoryStore::_recordAttemptResult(QSqlDatabase &db,
                                            const AttemptResult &attempt,
                                            QString *error)
{
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT result, result_recorded FROM post_runs WHERE run_id=? AND "
                             "post_id=?"));
    q.addBindValue(attempt.runId);
    q.addBindValue(attempt.postId);
    if (!q.exec() || !q.next()) {
        if (error)
            *error = QStringLiteral("unknown run %1").arg(attempt.runId);
        return false;
    }
    if (q.value(1).toInt() == 1) {
        if (q.value(0).toString() == attempt.result)
            return true;
        if (error)
            *error = QStringLiteral("contradictory_result: run %1 already ended %2")
                         .arg(attempt.runId, q.value(0).toString());
        return false;
    }
    q.finish();
    QSqlQuery status(db);
    status.prepare(QStringLiteral("SELECT status FROM posts WHERE id=?"));
    status.addBindValue(attempt.postId);
    if (!status.exec() || !status.next()) {
        if (error)
            *error = QStringLiteral("unknown post %1").arg(attempt.postId);
        return false;
    }
    const bool rewritesStatus = attempt.transferred
        || status.value(0).toString() == QLatin1String("queued");
    status.finish();
    return (!rewritesStatus
            || updatePostStatus(attempt.postId,
                                attempt.result,
                                0,
                                0,
                                0,
                                0,
                                attempt.avgSpeed,
                                error))
        && addActiveSeconds(attempt.postId, attempt.activeMs / 1000, error)
        && run(db,
               QStringLiteral("UPDATE post_runs SET result=?, result_recorded=1, end_cause=?, "
                              "state='settling', finalization_state='nzb_pending', "
                              "active_ms=active_ms+?, finished_at=? WHERE run_id=?"),
               { attempt.result,
                 attempt.endCause.isEmpty() ? QStringLiteral("normal") : attempt.endCause,
                 attempt.activeMs,
                 _now(),
                 attempt.runId },
               error);
}

//! F3 (complete) or abandon: the run ends, the entry leaves the queue. The post
//! keeps its owner: its local work (post actions, cleanup) is not over yet.
bool PostHistoryStore::_finishQueuedRun(QSqlDatabase &db,
                                        const FinalizationStep &step,
                                        QString *error)
{
    int rows = 0;
    const bool written = step.kind == FinalizationStep::Kind::Complete
        ? run(db,
              QStringLiteral(
                  "UPDATE post_runs SET state='terminal', finalization_state='complete', "
                  "finished_at=COALESCE(finished_at, ?) WHERE run_id=? AND post_id=? AND "
                  "result_recorded=1 AND finalization_state IN ('nzb_pending','complete')"),
              { _now(), step.runId, step.postId },
              error,
              &rows)
        : run(db,
              QStringLiteral(
                  "UPDATE post_runs SET state='terminal', finalization_state='abandoned', "
                  "result=COALESCE(result, 'interrupted'), result_recorded=1, "
                  "end_cause=COALESCE(end_cause, 'abandon'), "
                  "finished_at=COALESCE(finished_at, ?) WHERE run_id=? AND post_id=?"),
              { _now(), step.runId, step.postId },
              error,
              &rows);
    if (!written)
        return false;
    if (rows != 1) {
        if (error)
            *error = QStringLiteral("finalization_without_result: run %1").arg(step.runId);
        return false;
    }
    return run(db,
               QStringLiteral("DELETE FROM post_queue_intents WHERE target_post_id=?"),
               { step.postId },
               error)
        && run(db,
               QStringLiteral("DELETE FROM post_queue WHERE post_id=?"),
               { step.postId },
               error);
}

//! The local work of a post out of the queue is over: no session owns it any more.
bool PostHistoryStore::_releaseQueuedPost(QSqlDatabase &db, qint64 postId, QString *error)
{
    // Sources not back in place keep their owner: only it may settle them.
    return run(db,
               QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=? AND (owner_id IS NULL OR "
                              "owner_id=?) AND NOT EXISTS (SELECT 1 FROM post_queue WHERE "
                              "post_id=posts.id) AND NOT EXISTS (SELECT 1 FROM post_source_moves "
                              "WHERE post_id=posts.id AND state IN ('planned','moved','blocked'))"),
               { postId, _ownerId.isEmpty() ? nullString() : QVariant(_ownerId) },
               error)
        // Its NZB and NFO places go with its owner, not before.
        && _releaseDestination(db, postId, error);
}

bool PostHistoryStore::_admitQueueEntry(QSqlDatabase &db, QueueEntry &entry, QString *error)
{
    // What the admission checked, read again now that nobody else writes: a
    // file put at a source's path while it waited is not this post's (75.1).
    if (!_sourcesAsAdmitted(entry.options, error))
        return false;
    // A file the watcher reports that a live post already stands for, in any
    // queue or origin: nothing new, decided in this same transaction (C5.11).
    if (entry.origin == Origin::Auto) {
        qint64 byPost = 0;
        if (!_representedBy(db, entry.options, &byPost, error))
            return false;
        if (byPost) {
            _refused = CommitRefusal::Represented;
            if (error)
                *error = QStringLiteral("already_represented: post %1").arg(byPost);
            return false;
        }
    }
    // What it reads, and its NZB (and NFO) place, chosen before anything shows
    // its name: reserved together, never one inside the other (lot C5.9e).
    QList<PathRef> sources;
    QList<PathRef> destination;
    if (!_sourceRefs(entry.options, &sources, error)
        || !_chooseDestination(db, entry.options.job, sources, &destination, error))
        return false;
    destination << sources;
    entry.name = QFileInfo(entry.options.job.nzbFilePath).completeBaseName();
    const PostingJobOptions &job = entry.options.job;
    const QString rarPass = job.rarPass.isEmpty() ? job.declaredPassword : job.rarPass;
    const bool stored = _storePasswords && !rarPass.isEmpty();
    if (!run(db,
             QStringLiteral(
                 "INSERT INTO posts(created_at, nzb_name, nzb_path, status, rar_name, rar_pass,"
                 "has_password, password_stored, password_origin, from_addr, do_compress, do_par2,"
                 "obfuscate_articles, obfuscate_file_name, resume_state, owner_id) "
                 "VALUES(?, ?, ?, 'queued', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, NULL, ?)"),
             { _now(),
               QFileInfo(job.nzbFilePath).completeBaseName(),
               job.nzbFilePath,
               job.rarName,
               stored ? rarPass : QString(),
               rarPass.isEmpty() ? 0 : 1,
               stored ? 1 : 0,
               passwordOriginName(entry.options.passwordOrigin),
               QString::fromStdString(job.from),
               job.doCompress ? 1 : 0,
               job.doPar2 ? 1 : 0,
               job.obfuscateArticles ? 1 : 0,
               job.obfuscateFileName ? 1 : 0,
               _ownerId.isEmpty() ? nullString() : QVariant(_ownerId) },
             error))
        return false;
    QSqlQuery last(db);
    if (!last.exec(QStringLiteral("SELECT last_insert_rowid()")) || !last.next()) {
        _setQueryError(error, last);
        return false;
    }
    entry.postId = last.value(0).toLongLong();
    for (const QString &group : job.grpList)
        if (!run(db,
                 QStringLiteral("INSERT INTO post_groups(post_id, group_name) VALUES(?, ?)"),
                 { entry.postId, group },
                 error))
            return false;
    PostInfo info;
    info.par2Pct = job.describedPar2Pct();
    info.articleSizeBytes = job.articleSizeBytes;
    info.sourcePath = job.inputPaths.isEmpty() ? QString() : job.inputPaths.first();
    info.originalName = info.sourcePath.isEmpty() ? QString()
                                                  : QFileInfo(info.sourcePath).fileName();
    info.appVersion = QStringLiteral(APP_VERSION);
    if (!_writePostInfo(db, entry.postId, info, error)
        || !_writePostMeta(db, entry.postId, job.meta, error))
        return false;
    entry.runNo = 1;
    entry.runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (!run(db,
             QStringLiteral("INSERT INTO post_runs(run_id, post_id, run_no, created_at, state) "
                            "VALUES(?, ?, 1, ?, 'queued')"),
             { entry.runId, entry.postId, _now() },
             error)
        || !run(db,
                QStringLiteral("UPDATE post_info SET current_run_id=? WHERE post_id=?"),
                { entry.runId, entry.postId },
                error))
        return false;
    return _writeQueueEntry(db, entry, true, error)
        && _reservePathsIn(db, entry.postId, entry.runId, destination, error)
        && _captureSourceInventory(db, entry.postId, entry.options, error);
}

//! A post of the history queued again: its next run, its owner, its queue row.
//! Its status and its earlier results stay as they are until it transfers.
//! A finalization only, read again where it is admitted (lot C6.5d): no run of
//! the post finalized, every file whole and named by its Message-IDs, as many
//! files as a count attests; then its manifest engaged.
bool PostHistoryStore::_engageFinalizationOnly(QSqlDatabase &db, qint64 postId, QString *error)
{
    const auto allowed = _stringsIn(
        db,
        QStringLiteral(
            "SELECT (NOT EXISTS (SELECT 1 FROM post_runs r WHERE r.post_id=p.id AND "
            "r.finalization_state='complete')) AND EXISTS (SELECT 1 FROM post_files f WHERE "
            "f.post_id=p.id) AND NOT EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=p.id AND "
            "((SELECT COUNT(*) FROM post_articles a WHERE a.file_id=f.id AND a.status='posted' "
            "AND COALESCE(a.msg_id, '')<>'')<f.total_articles OR EXISTS (SELECT 1 FROM "
            "post_articles a WHERE a.file_id=f.id AND (a.status<>'posted' OR "
            "COALESCE(a.msg_id, '')='')))) AND (SELECT COUNT(*) FROM post_files f WHERE "
            "f.post_id=p.id)=COALESCE(i.transfer_manifest_files, NULLIF(p.nb_files, 0), -1) "
            "FROM posts p LEFT JOIN post_info i ON i.post_id=p.id WHERE p.id=?"),
        { postId },
        error);
    if (!allowed)
        return false;
    if (allowed->value(0) != QLatin1String("1")) {
        _refused = CommitRefusal::Ineligible;
        if (error)
            *error = QStringLiteral("not_finalizable: post %1 was finalized, or has something "
                                    "left to send, since it was checked")
                         .arg(postId);
        return false;
    }
    return run(db,
               QStringLiteral("INSERT OR IGNORE INTO post_info(post_id) VALUES(?)"),
               { postId },
               error)
        && run(db,
               QStringLiteral("UPDATE post_info SET transfer_manifest_complete=1, "
                              "transfer_manifest_files=COALESCE(transfer_manifest_files, (SELECT "
                              "NULLIF(nb_files, 0) FROM posts WHERE id=?)) WHERE post_id=?"),
               { postId, postId },
               error);
}

bool PostHistoryStore::_admitExistingQueueEntry(QSqlDatabase &db,
                                                QueueEntry &entry,
                                                QString *error,
                                                bool finalizationOnly)
{
    if (finalizationOnly && !_engageFinalizationOnly(db, entry.postId, error))
        return false;
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT (SELECT COALESCE(MAX(run_no), 0) + 1 FROM post_runs WHERE "
                             "post_id=p.id) FROM posts p WHERE p.id=? AND (p.owner_id IS NULL "
                             "OR p.owner_id=?)"));
    q.addBindValue(entry.postId);
    q.addBindValue(_ownerId);
    if (!q.exec() || !q.next()) {
        if (error)
            *error = q.lastError().text().isEmpty()
                ? QStringLiteral("post %1 is unknown or owned by another session").arg(entry.postId)
                : q.lastError().text();
        return false;
    }
    entry.runNo = q.value(0).toInt();
    entry.runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    return run(db,
               QStringLiteral("INSERT INTO post_runs(run_id, post_id, run_no, created_at, state) "
                              "VALUES(?, ?, ?, ?, 'queued')"),
               { entry.runId, entry.postId, entry.runNo, _now() },
               error)
        && run(db,
               QStringLiteral("INSERT OR IGNORE INTO post_info(post_id) VALUES(?)"),
               { entry.postId },
               error)
        && run(db,
               QStringLiteral("UPDATE post_info SET current_run_id=? WHERE post_id=?"),
               { entry.runId, entry.postId },
               error)
        && run(db,
               QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"),
               { _ownerId.isEmpty() ? nullString() : QVariant(_ownerId), entry.postId },
               error)
        && _writeQueueEntry(db, entry, true, error)
        && _reserveOwnDestination(db, entry, error, finalizationOnly);
}

//! A resume writes where its post always did: that place again, never another
//! name; held by another live post, the resume is refused.
bool PostHistoryStore::_reserveOwnDestination(QSqlDatabase &db,
                                              const QueueEntry &entry,
                                              QString *error,
                                              bool destinationOnly)
{
    // What it reads again: its sources, but not the files of its own kept set
    // that the set's reserved folder holds already (lot C5.9e). A set of an
    // older base, without that reservation, has its files reserved here.
    PersistedQueueOptions reading = entry.options;
    QSqlQuery own(db);
    own.prepare(QStringLiteral("SELECT a.path, r.path_key FROM post_run_artifacts a JOIN "
                               "post_artifact_sets s ON s.artifact_set_id=a.artifact_set_id JOIN "
                               "post_path_refs r ON r.artifact_set_id=s.artifact_set_id AND "
                               "r.role='workspace' AND r.released_at IS NULL WHERE s.post_id=? "
                               "AND s.state<>'discarded'"));
    own.addBindValue(entry.postId);
    if (!own.exec()) {
        _setQueryError(error, own);
        return false;
    }
    QMultiHash<QString, QString> held; // artifact path -> folder key holding it
    while (own.next())
        held.insert(own.value(0).toString(), own.value(1).toString());
    reading.sources.erase(std::remove_if(reading.sources.begin(),
                                         reading.sources.end(),
                                         [&held](const PersistedSource &source) {
        const auto key = pathkey::of(source.path);
        const QList<QString> folders = held.values(source.path);
        return key && std::any_of(folders.cbegin(), folders.cend(), [&key](const QString &folder) {
            return pathkey::covers(folder, *key);
        });
    }),
                          reading.sources.end());
    // A finalization only reads nothing: its destination alone (lot C6.5d),
    // its NZB without the NFO it never copies (review 66a.7).
    PostingJobOptions writing = entry.options.job;
    if (destinationOnly) {
        reading.sources.clear();
        writing.copyNfoWithNzb = false;
    }
    QList<PathRef> destination;
    QList<PathRef> sources;
    if (!_destinationRefs(writing, &destination, error) || !_sourceRefs(reading, &sources, error))
        return false;
    return _reservePathsIn(db, entry.postId, entry.runId, destination + sources, error);
}

//! Current and retained sets are recorded; a set the entry let go of is
//! invalidated (its files are cleaned up by the recovery lot, never here). A
//! set is verified only by recordPreparedArtifacts(), with its complete list,
//! never because the model says the entry is prepared.
bool PostHistoryStore::_writeArtifactSets(QSqlDatabase &db, const QueueEntry &entry, QString *error)
{
    QList<std::pair<ArtifactSetRef, QString>> sets;
    if (!entry.artifacts.isNull())
        sets.append({ entry.artifacts, QStringLiteral("preparing") });
    for (const ArtifactSetRef &kept : entry.retainedSets)
        sets.append({ kept, QStringLiteral("invalidated") });
    QStringList keep;
    for (const auto &[set, state] : sets) {
        keep << set.id;
        // Kept by keepRar: a set let go of and retained, or the current one
        // while keepRar asks for it, which a recovery after F3 must know once
        // the entry is gone (lot C6.2).
        const bool retained = state == QStringLiteral("invalidated") || entry.options.job.keepRar;
        if (!run(db,
                 QStringLiteral(
                     "INSERT INTO post_artifact_sets(artifact_set_id, post_id, created_by_run, "
                     "generation,"
                     "recipe_revision, state, retained, retention_known, root, bytes, created_at) "
                     "VALUES(?, ?, ?, ?, ?, ?, ?, 1, ?, ?, ?) ON CONFLICT(artifact_set_id) DO "
                     "UPDATE SET state=CASE WHEN excluded.state='invalidated' THEN 'invalidated' "
                     "ELSE post_artifact_sets.state END, retained=excluded.retained, "
                     "retention_known=1, bytes=CASE WHEN "
                     "EXISTS (SELECT 1 FROM post_run_artifacts a WHERE a.artifact_set_id="
                     "post_artifact_sets.artifact_set_id) THEN post_artifact_sets.bytes ELSE "
                     "excluded.bytes END"),
                 { set.id,
                   entry.postId,
                   entry.runId,
                   set.generation,
                   static_cast<qint64>(set.recipeRevision),
                   state,
                   retained ? 1 : 0,
                   set.root,
                   set.bytes,
                   _now() },
                 error))
            return false;
    }
    QStringList marks;
    QVariantList values{ entry.postId };
    for (const QString &id : keep) {
        marks << QStringLiteral("?");
        values << id;
    }
    const QString others = keep.isEmpty()
        ? QString()
        : QStringLiteral(" AND artifact_set_id NOT IN (%1)").arg(marks.join(QLatin1Char(',')));
    // Let go of: what keepRar decided for it stays (a resume lets its set go
    // and keeps that choice), and so does not knowing it (lot C6.2).
    return run(db,
               QStringLiteral("UPDATE post_artifact_sets SET state='invalidated' WHERE post_id=? "
                              "AND state IN ('preparing','verified')%1")
                   .arg(others),
               values,
               error);
}

bool PostHistoryStore::_writeQueueEntry(QSqlDatabase &db,
                                        const QueueEntry &entry,
                                        bool insert,
                                        QString *error,
                                        bool runFollows)
{
    const auto encoded = optionscodec::encode(entry.options);
    if (!encoded.ok()) {
        if (error)
            *error = QStringLiteral("queue options: %1").arg(encoded.error);
        return false;
    }
    if (!ensureOrderRow(db, entry.queueId, entry.domain, error)
        || !_writeArtifactSets(db, entry, error))
        return false;
    const QVariantList common{
        entry.queueId,
        restoreState(entry.domain),
        entry.runId,
        static_cast<qint64>(entry.recipeRevision),
        originName(entry.origin),
        entry.tabNumber > 0 ? QVariant(entry.tabNumber) : QVariant(QMetaType::fromType<int>()),
        entry.held ? 1 : 0,
        entry.blocked.isBlocked() ? QVariant(entry.blocked.code) : nullString(),
        blockedParams(entry.blocked),
        lifecycleName(entry.lifecycle),
        entry.artifacts.isNull() ? nullString() : QVariant(entry.artifacts.id),
        entry.sourceBytes,
        QString::fromUtf8(QJsonDocument(encoded.json).toJson(QJsonDocument::Compact)),
        _now()
    };
    int rows = 1;
    if (insert) {
        QVariantList values{ entry.postId };
        values << common << entry.enqueuedAt.toUTC().toString(Qt::ISODate);
        if (!run(db,
                 QStringLiteral(
                     "INSERT INTO post_queue(post_id, queue_id, restore_state, run_id, "
                     "recipe_revision,"
                     "origin, tab_number, held, blocked_reason, blocked_params_json, stage,"
                     "current_artifact_set_id, source_bytes, options_json, updated_at, enqueued_at,"
                     "position) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0)"),
                 values,
                 error))
            return false;
    } else {
        QVariantList values = common;
        values << entry.postId;
        if (!run(db,
                 QStringLiteral(
                     "UPDATE post_queue SET queue_id=?, restore_state=?, run_id=?, "
                     "recipe_revision=?,"
                     "origin=?, tab_number=?, held=?, blocked_reason=?, blocked_params_json=?, "
                     "stage=?,"
                     "current_artifact_set_id=?, source_bytes=?, options_json=?, updated_at=? "
                     "WHERE post_id=?"),
                 values,
                 error,
                 &rows))
            return false;
    }
    if (rows != 1) {
        if (error)
            *error = QStringLiteral("queue entry %1 is missing").arg(entry.postId);
        return false;
    }
    // Engaged at its admission (a resume from the history), its files are
    // counted then; afterwards, never from rows that may have gone since.
    if (entry.transferManifestEngaged
        && !run(db,
                QStringLiteral("UPDATE post_info SET transfer_manifest_complete=1, "
                               "transfer_manifest_files=COALESCE(transfer_manifest_files, %1) "
                               "WHERE post_id=?")
                    .arg(insert ? QStringLiteral("(SELECT NULLIF(nb_files, 0) FROM posts WHERE "
                                                 "id=post_info.post_id), CASE WHEN "
                                                 "transfer_manifest_complete=0 THEN (SELECT "
                                                 "COUNT(*) FROM post_files WHERE "
                                                 "post_id=post_info.post_id) END")
                                : QStringLiteral("(SELECT NULLIF(nb_files, 0) FROM posts WHERE "
                                                 "id=post_info.post_id)")),
                { entry.postId },
                error))
        return false;
    // The run follows its entry until it has a result; a restored entry's
    // run keeps what it went through (lot C6.4).
    const QString state = runState(entry);
    if (runFollows
        && !run(
            db,
            QStringLiteral(
                "UPDATE post_runs SET state=?, started_at=CASE WHEN ?='posting' THEN "
                "COALESCE(started_at, ?) ELSE started_at END WHERE run_id=? AND result_recorded=0"),
            { state, state, _now(), entry.runId },
            error))
        return false;
    return insert || _mirrorQueuedPost(db, entry, error);
}

//! When an edit changes it, a password entered before any transfer is the
//! post's from now on: the password flags of a queued post follow its recipe
//! (lot C6.4), never an ordinary write (a hold, a purge since): without
//! one, none is said; with one, it is written as the history keeps passwords,
//! and an older one the history keeps but the recipe no longer has is never
//! said to be this post's again.
bool PostHistoryStore::_mirrorPassword(QSqlDatabase &db, const QueueEntry &entry, QString *error)
{
    const PostingJobOptions &job = entry.options.job;
    const QString secret = job.rarPass.isEmpty() ? job.declaredPassword : job.rarPass;
    if (entry.options.passwordOrigin == PasswordOrigin::Absent && secret.isEmpty())
        return run(db,
                   QStringLiteral("UPDATE posts SET has_password=0, password_stored=0 WHERE id=? "
                                  "AND status='queued' AND (has_password<>0 OR "
                                  "password_stored<>0)"),
                   { entry.postId },
                   error);
    if (secret.isEmpty()) // its own, not known to this session: nothing to say of it
        return run(db,
                   QStringLiteral("UPDATE posts SET has_password=1 WHERE id=? AND "
                                  "status='queued' AND has_password<>1"),
                   { entry.postId },
                   error);
    if (_storePasswords)
        return run(db,
                   QStringLiteral("UPDATE posts SET rar_pass=?, has_password=1, password_stored=1 "
                                  "WHERE id=? AND status='queued' AND (rar_pass IS NULL OR "
                                  "rar_pass<>? OR password_stored<>1 OR has_password<>1)"),
                   { secret, entry.postId, secret },
                   error);
    return run(db,
               QStringLiteral("UPDATE posts SET has_password=1, password_stored=CASE WHEN "
                              "rar_pass=? THEN password_stored ELSE 0 END WHERE id=? AND "
                              "status='queued'"),
               { secret, entry.postId },
               error);
}

//! Before its transfer, an edited recipe is also what History must show.
bool PostHistoryStore::_mirrorQueuedPost(QSqlDatabase &db, const QueueEntry &entry, QString *error)
{
    const PostingJobOptions &job = entry.options.job;
    int rows = 0;
    if (!run(db,
             QStringLiteral(
                 "UPDATE posts SET nzb_name=?, nzb_path=?, rar_name=?, from_addr=?, do_compress=?,"
                 "do_par2=?, obfuscate_articles=?, obfuscate_file_name=? "
                 "WHERE id=? AND status='queued'"),
             { QFileInfo(job.nzbFilePath).completeBaseName(),
               job.nzbFilePath,
               job.rarName,
               QString::fromStdString(job.from),
               job.doCompress ? 1 : 0,
               job.doPar2 ? 1 : 0,
               job.obfuscateArticles ? 1 : 0,
               job.obfuscateFileName ? 1 : 0,
               entry.postId },
             error,
             &rows))
        return false;
    if (rows == 0)
        return true; // already started: the transfer owns the history row now
    if (!run(db,
             QStringLiteral("DELETE FROM post_groups WHERE post_id=?"),
             { entry.postId },
             error))
        return false;
    for (const QString &group : job.grpList)
        if (!run(db,
                 QStringLiteral("INSERT INTO post_groups(post_id, group_name) VALUES(?, ?)"),
                 { entry.postId, group },
                 error))
            return false;
    return true;
}

bool PostHistoryStore::_renewQueueRun(QSqlDatabase &db,
                                      qint64 postId,
                                      qint64 activeMs,
                                      QString *runId,
                                      int *runNo,
                                      QString *error,
                                      bool technical)
{
    QSqlQuery q(db);
    q.prepare(
        QStringLiteral("SELECT q.run_id, (SELECT COALESCE(MAX(run_no), 0) + 1 FROM post_runs r "
                       "WHERE r.post_id = q.post_id), (SELECT result_recorded FROM post_runs c "
                       "WHERE c.run_id = q.run_id) FROM post_queue q WHERE q.post_id=?"));
    q.addBindValue(postId);
    if (!q.exec() || !q.next()) {
        if (error)
            *error = q.lastError().text().isEmpty()
                ? QStringLiteral("queue entry %1 is missing").arg(postId)
                : q.lastError().text();
        return false;
    }
    if (q.value(2).toInt() == 1) {
        // F1 engaged its finalization: a restart would lose it.
        if (error)
            *error = QStringLiteral("finalization_engaged: post %1").arg(postId);
        return false;
    }
    const QString previous = q.value(0).toString();
    *runNo = q.value(1).toInt();
    *runId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    q.finish();
    return run(db,
               QStringLiteral("UPDATE post_runs SET state='interrupted', result='interrupted', "
                              "result_recorded=1, end_cause=?, finished_at=?, "
                              "active_ms=active_ms+? WHERE run_id=? AND result_recorded=0"),
               { technical ? QStringLiteral("technical") : QStringLiteral("keep"),
                 _now(),
                 activeMs,
                 previous },
               error)
        && addActiveSeconds(postId, activeMs / 1000, error)
        && run(db,
               QStringLiteral("INSERT INTO post_runs(run_id, post_id, run_no, created_at, state) "
                              "VALUES(?, ?, ?, ?, 'queued')"),
               { *runId, postId, *runNo, _now() },
               error)
        && run(db,
               QStringLiteral("UPDATE post_queue SET run_id=? WHERE post_id=?"),
               { *runId, postId },
               error)
        && run(db,
               QStringLiteral("UPDATE post_info SET current_run_id=? WHERE post_id=?"),
               { *runId, postId },
               error);
}

//! Ends the current run of @p postId with a known outcome, before its retirement.
//! A post that never transferred takes the outcome as its status; a resume keeps
//! its own, and with it what it can still resume.
bool PostHistoryStore::_recordRunOutcome(QSqlDatabase &db,
                                         qint64 postId,
                                         const RunOutcome &outcome,
                                         QString *error)
{
    return run(db,
               QStringLiteral(
                   "UPDATE post_runs SET state='terminal', result=?, result_recorded=1, "
                   "end_cause=?, finished_at=?, supervision_json=COALESCE(?, supervision_json) "
                   "WHERE run_id=(SELECT run_id FROM post_queue WHERE post_id=?) AND "
                   "result_recorded=0"),
               { outcome.result,
                 outcome.endCause,
                 _now(),
                 outcome.diagnosticJson.isEmpty() ? nullString() : QVariant(outcome.diagnosticJson),
                 postId },
               error)
        && run(db,
               QStringLiteral("UPDATE posts SET status=?, finished_at=? WHERE id=? AND "
                              "status='queued'"),
               { outcome.result, _now(), postId },
               error);
}

namespace
{

//! A post still 'posting' as it leaves the queue (kept at a close, then
//! removed or abandoned) ended without an outcome: what it transferred makes it
//! resumable from the history at once, as the next start would have found it;
//! with nothing transferred, there is nothing to resume (review 128.6).
bool settleUnfinishedPost(QSqlDatabase &db, qint64 postId, const QString &now, QString *error)
{
    const QString stopped = QStringLiteral("application stopped before confirmation");
    const QString files = QStringLiteral("SELECT f.id FROM post_files f JOIN posts p ON "
                                         "p.id=f.post_id WHERE p.id=? AND p.status='posting'");
    return run(db,
               QStringLiteral("UPDATE post_articles SET status='unknown', error=?, updated_at=? "
                              "WHERE status='posting' AND file_id IN (%1)")
                   .arg(files),
               { stopped, now, postId },
               error)
        && run(db,
               QStringLiteral("UPDATE post_article_attempts SET status='unknown', error=?, "
                              "finished_at=? WHERE status='posting' AND file_id IN (%1)")
                   .arg(files),
               { stopped, now, postId },
               error)
        && run(db,
               QStringLiteral("UPDATE posts SET status='resumable', resume_state='resumable', "
                              "resume_reason='removed from the queue while posting' WHERE id=? "
                              "AND status='posting' AND EXISTS (SELECT 1 FROM post_files WHERE "
                              "post_id=posts.id)"),
               { postId },
               error)
        && run(db,
               QStringLiteral("UPDATE posts SET status='cancelled', resume_state=NULL, "
                              "resume_reason='posting never started; nothing to resume', "
                              "finished_at=COALESCE(finished_at, ?) WHERE id=? AND "
                              "status='posting'"),
               { now, postId },
               error);
}

} // namespace

bool PostHistoryStore::_closeRetiredRun(QSqlDatabase &db, qint64 postId, QString *error)
{
    // A run that transferred ends with the outcome its post recorded.
    return run(db,
               QStringLiteral(
                   "UPDATE post_runs SET state='terminal', result=(SELECT CASE status WHEN "
                   "'success' THEN 'success' WHEN 'partial' THEN 'partial' WHEN 'cancelled' THEN "
                   "'cancelled' ELSE 'failed' END FROM posts WHERE id=?), result_recorded=1, "
                   "end_cause=(SELECT CASE status WHEN 'cancelled' THEN 'user_stop' ELSE 'normal' "
                   "END FROM posts WHERE id=?), finished_at=? WHERE run_id=(SELECT run_id FROM "
                   "post_queue WHERE post_id=?) AND result_recorded=0 AND state IN "
                   "('posting','settling')"),
               { postId, postId, _now(), postId },
               error)
        && run(db,
               QStringLiteral(
                   "UPDATE post_runs SET state='terminal', result='cancelled', result_recorded=1, "
                   "end_cause='abandon', finished_at=? WHERE run_id=(SELECT run_id FROM post_queue "
                   "WHERE post_id=?) AND result_recorded=0 AND state IN ('queued','preparing')"),
               { _now(), postId },
               error)
        && run(db,
               QStringLiteral("UPDATE posts SET status='cancelled', finished_at=? WHERE id=? AND "
                              "status='queued'"),
               { _now(), postId },
               error)
        && settleUnfinishedPost(db, postId, _now(), error);
}

//! The entry leaves the queue. A post that never started becomes 'cancelled'
//! and is released; a started one keeps its history and its resumability.
bool PostHistoryStore::_retireQueueEntry(QSqlDatabase &db,
                                         qint64 postId,
                                         QString *error,
                                         bool discardRetained)
{
    return _closeRetiredRun(db, postId, error)
        // Its prepared archives deleted though keepRar kept them, as asked:
        // those no resume needs (review 66d.5).
        && (!discardRetained
            || run(db,
                   QStringLiteral("UPDATE post_artifact_sets SET retained=0, retention_known=1 "
                                  "WHERE post_id=? AND state<>'discarded'"),
                   { postId },
                   error))
        // Out of the queue, a post belongs to no session any more, unless its
        // sources are not back in place yet, or files of it are still to go:
        // this session cleans them, or the next start (review 66d.5).
        && run(db,
               QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=? AND NOT EXISTS (SELECT 1 "
                              "FROM post_source_moves WHERE post_id=posts.id AND state IN "
                              "('planned','moved','blocked')) AND NOT EXISTS (SELECT 1 FROM "
                              "post_artifact_sets s JOIN posts p ON p.id=s.post_id WHERE "
                              "s.post_id=posts.id AND %1)")
                   .arg(cleanableSet()),
               { postId },
               error)
        && run(db,
               QStringLiteral("DELETE FROM post_queue_intents WHERE target_post_id=?"),
               { postId },
               error)
        && run(db, QStringLiteral("DELETE FROM post_queue WHERE post_id=?"), { postId }, error)
        && _releaseDestination(db, postId, error);
}

std::optional<bool> PostHistoryStore::hasFinalizedRun(qint64 postId, QString *error)
{
    const auto runs = _strings(QStringLiteral("SELECT run_id FROM post_runs WHERE post_id=? AND "
                                              "finalization_state='complete' LIMIT 1"),
                               { postId },
                               error);
    if (!runs)
        return std::nullopt;
    return !runs->isEmpty();
}

std::optional<bool> PostHistoryStore::manifestIntact(qint64 postId, QString *error)
{
    // Every file a part of, every part within its file, numbered from 1 with no
    // gap, and as many files as its manifest was engaged with (or its post
    // ended with), when that is known.
    const auto intact = _strings(
        QStringLiteral(
            "SELECT (NOT EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=p.id AND "
            "(COALESCE(f.total_articles, 0)<=0 OR EXISTS (SELECT 1 FROM post_articles a WHERE "
            "a.file_id=f.id AND (a.part<1 OR a.part>f.total_articles))))) AND (SELECT COUNT(*)>0 "
            "AND COUNT(*)=COALESCE(MAX(ordinal), 0) AND COALESCE(MIN(ordinal), 1)=1 AND "
            "COUNT(*)=COALESCE(i.transfer_manifest_files, NULLIF(p.nb_files, 0), COUNT(*)) FROM "
            "post_files WHERE post_id=p.id) FROM posts p LEFT JOIN post_info i ON i.post_id=p.id "
            "WHERE p.id=?"),
        { postId },
        error);
    if (!intact)
        return std::nullopt;
    if (intact->isEmpty()) {
        if (error)
            *error = QStringLiteral("history post %1 was not found").arg(postId);
        return std::nullopt;
    }
    return intact->first().toInt() != 0;
}

// --- restoration (lot C6.4) ---------------------------------------------------------------

std::optional<RestoreFacts> PostHistoryStore::restoreFacts(qint64 postId, QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    // One read: the facts of a post as one commit left them.
    if (!db.isOpen() || !db.transaction()) {
        if (error && db.isOpen())
            *error = db.lastError().text();
        return std::nullopt;
    }
    RestoreFacts facts;
    const bool read = _readRestoreFacts(db, postId, &facts, error);
    db.rollback(); // nothing written
    if (!read)
        return std::nullopt;
    return facts;
}

bool PostHistoryStore::_readRestoreFacts(QSqlDatabase &db,
                                         qint64 postId,
                                         RestoreFacts *facts,
                                         QString *error)
{
    QSqlQuery q(db);
    // A file whose articles are all durably posted needs nothing more; one
    // with no article to post, or a part outside it, contradicts its manifest.
    q.prepare(QStringLiteral(
        "SELECT q.run_id, COALESCE(r.state, ''), COALESCE(r.finalization_state, 'none'), "
        "COALESCE(r.result_recorded, 0), EXISTS (SELECT 1 FROM post_files f WHERE "
        "f.post_id=q.post_id), COALESCE(i.transfer_manifest_complete, 0), (NOT EXISTS (SELECT 1 "
        "FROM post_files f WHERE f.post_id=q.post_id AND (COALESCE(f.total_articles, 0)<=0 OR "
        "EXISTS (SELECT 1 FROM post_articles a WHERE a.file_id=f.id AND (a.part<1 OR "
        "a.part>f.total_articles OR (a.status='posted' AND COALESCE(a.msg_id, '')=''))))) AND "
        "(SELECT COUNT(*)=COALESCE(MAX(ordinal), 0) AND "
        "COALESCE(MIN(ordinal), 1)=1 AND (COALESCE(i.transfer_manifest_complete, 0)=0 OR "
        "COUNT(*)=COALESCE(i.transfer_manifest_files, NULLIF(p.nb_files, 0), -1)) FROM "
        "post_files WHERE post_id=q.post_id)), "
        "(SELECT COUNT(*) FROM post_files f WHERE f.post_id=q.post_id AND ((SELECT COUNT(*) FROM "
        "post_articles a WHERE a.file_id=f.id AND a.status='posted')<f.total_articles OR EXISTS "
        "(SELECT 1 FROM post_articles a WHERE a.file_id=f.id AND a.status<>'posted'))), EXISTS "
        "(SELECT 1 FROM post_source_moves m WHERE m.post_id=q.post_id AND m.state IN ('planned',"
        "'moved','blocked')), COALESCE(q.current_artifact_set_id, ''), COALESCE(s.state, ''), "
        "COALESCE(s.tool_state, ''), p.owner_id, q.queue_id, q.restore_state, q.recipe_revision, "
        "(SELECT COUNT(*) || ':' || TOTAL(f.ordinal) || ':' || TOTAL(f.size_bytes) || ':' || "
        "TOTAL(f.mtime_epoch) || ':' || TOTAL(f.total_articles) FROM post_files f WHERE "
        "f.post_id=q.post_id) || '/' || (SELECT COUNT(*) || ':' || TOTAL(a.part) || ':' || "
        "TOTAL(a.pos) || ':' || TOTAL(a.bytes) || ':' || TOTAL(a.status='posted') FROM "
        "post_articles a JOIN post_files f ON f.id=a.file_id WHERE f.post_id=q.post_id) || '/' || "
        "COALESCE(i.article_size_bytes, -1) || '/' || COALESCE(p.nb_files, 0) || '/' || "
        "COALESCE(i.transfer_manifest_files, -1), (SELECT group_concat(n, char(10)) FROM (SELECT "
        "f.ordinal || '|' || COALESCE(f.original_path, '') || '|' || COALESCE(f.size_bytes, 0) || "
        "'|' || COALESCE(f.mtime_epoch, 0) AS n FROM post_files f WHERE f.post_id=q.post_id AND "
        "((SELECT COUNT(*) FROM post_articles a WHERE a.file_id=f.id AND a.status='posted')<"
        "f.total_articles OR EXISTS (SELECT 1 FROM post_articles a WHERE a.file_id=f.id AND "
        "a.status<>'posted')) ORDER BY f.ordinal)) "
        "FROM post_queue q JOIN posts p ON p.id=q.post_id "
        "LEFT JOIN post_runs r ON r.run_id=q.run_id LEFT JOIN post_info i ON i.post_id=q.post_id "
        "LEFT JOIN post_artifact_sets s ON s.artifact_set_id=q.current_artifact_set_id WHERE "
        "q.post_id=?"));
    q.addBindValue(postId);
    if (!q.exec()) {
        _setQueryError(error, q);
        return false;
    }
    if (!q.next()) {
        if (q.lastError().isValid())
            _setQueryError(error, q);
        else if (error)
            *error = QStringLiteral("stale_run: post %1 is not queued").arg(postId);
        return false;
    }
    if (_ownerId.isEmpty() || q.value(12).toString() != _ownerId) {
        if (error)
            *error = QStringLiteral("not_owner: post %1 belongs to another session").arg(postId);
        return false;
    }
    facts->runId = q.value(0).toString();
    facts->runState = q.value(1).toString();
    facts->finalization = q.value(2).toString();
    facts->resultRecorded = q.value(3).toInt() != 0;
    facts->hasFiles = q.value(4).toInt() != 0;
    facts->manifestComplete = q.value(5).toInt() != 0;
    facts->manifestConsistent = q.value(6).toInt() != 0;
    facts->filesRemaining = q.value(7).toInt();
    facts->unsettledMoves = q.value(8).toInt() != 0;
    facts->setId = q.value(9).toString();
    facts->setState = q.value(10).toString();
    facts->setToolState = q.value(11).toString();
    facts->queueId = q.value(13).toString();
    facts->restoreState = q.value(14).toString();
    facts->recipeRevision = static_cast<quint64>(q.value(15).toLongLong());
    facts->manifestPrint = q.value(16).toString();
    facts->neededFiles = q.value(17).toString();
    q.finish();
    // Its geometry, checked exactly as a resume needs it (files, parts and
    // their places against one article size): read again under the guard.
    if (facts->hasFiles) {
        PostDetails details;
        if (!loadPostDetails(postId, &details, error))
            return false;
        facts->articleSize = details.articleSizeBytes;
    }
    return true;
}

//! A restoration is written only while the facts it was decided on hold.
bool PostHistoryStore::_checkRestoreGuards(QSqlDatabase &db,
                                           const QueueTransaction &transaction,
                                           QString *error)
{
    for (auto it = transaction.restoreGuards.cbegin(); it != transaction.restoreGuards.cend();
         ++it) {
        RestoreFacts now;
        if (!_readRestoreFacts(db, it.key(), &now, error))
            return false;
        if (now != it.value()) {
            if (error)
                *error = QStringLiteral("stale_facts: post %1").arg(it.key());
            return false;
        }
    }
    return true;
}

//! An entry whose post is already over leaves: its run and result stay as
//! they are, and so does its owner, until what is left of it is recovered.
bool PostHistoryStore::_retireRestoredEntry(QSqlDatabase &db, qint64 postId, QString *error)
{
    return run(db,
               QStringLiteral("DELETE FROM post_queue_intents WHERE target_post_id=?"),
               { postId },
               error)
        && run(db, QStringLiteral("DELETE FROM post_queue WHERE post_id=?"), { postId }, error);
}

//! A generated password drawn again before any transfer is the post's from now
//! on, kept as the history keeps passwords (§5.3): with the rest of its
//! restoration, never alone.
bool PostHistoryStore::_recordDrawnSecret(QSqlDatabase &db,
                                          qint64 postId,
                                          const QString &secret,
                                          QString *error)
{
    int rows = 0;
    if (!run(db,
             QStringLiteral("UPDATE posts SET rar_pass=?, has_password=1, password_stored=?, "
                            "password_origin='generated' WHERE id=? AND status='queued'"),
             { _storePasswords ? QVariant(secret) : nullString(), _storePasswords ? 1 : 0, postId },
             error,
             &rows))
        return false;
    if (rows != 1) {
        if (error)
            *error = QStringLiteral("stale_facts: post %1 has begun").arg(postId);
        return false;
    }
    return true;
}

//! What a cut transfer had on its way is unknown, for this post only: what
//! is posted and its Message-IDs stay.
bool PostHistoryStore::_normalizeCaughtArticles(QSqlDatabase &db, qint64 postId, QString *error)
{
    const QString stopped = QStringLiteral("application stopped before confirmation");
    return run(db,
               QStringLiteral("UPDATE post_articles SET status='unknown', error=?, "
                              "updated_at=datetime('now') WHERE status='posting' AND file_id IN "
                              "(SELECT id FROM post_files WHERE post_id=?)"),
               { stopped, postId },
               error)
        && run(db,
               QStringLiteral("UPDATE post_article_attempts SET status='unknown', error=?, "
                              "finished_at=datetime('now') WHERE status='posting' AND file_id IN "
                              "(SELECT id FROM post_files WHERE post_id=?)"),
               { stopped, postId },
               error);
}

bool PostHistoryStore::_writeQueueOrder(QSqlDatabase &db,
                                        const QString &queueId,
                                        Domain domain,
                                        const QList<qint64> &ids,
                                        quint64 revision,
                                        QString *error)
{
    if (!ensureOrderRow(db, queueId, domain, error))
        return false;
    for (int i = 0; i < ids.size(); ++i)
        if (!run(db,
                 QStringLiteral("UPDATE post_queue SET position=?, queue_id=?, restore_state=? "
                                "WHERE post_id=?"),
                 { i, queueId, restoreState(domain), ids.at(i) },
                 error))
            return false;
    return run(
        db,
        QStringLiteral(
            "UPDATE post_queue_orders SET order_revision=? WHERE queue_id=? AND restore_state=?"),
        { static_cast<qint64>(revision), queueId, restoreState(domain) },
        error);
}

bool PostHistoryStore::_writeQueueIntent(QSqlDatabase &db,
                                         const QueueTransaction &transaction,
                                         QString *error)
{
    if (!transaction.dropIntentId.isEmpty()
        && !run(db,
                QStringLiteral("DELETE FROM post_queue_intents WHERE intent_id=?"),
                { transaction.dropIntentId },
                error))
        return false;
    if (!transaction.setIntent)
        return true;
    const PostNowIntent &intent = *transaction.setIntent;
    // What INSERT OR REPLACE did, spelled out: its implicit delete fires no
    // trigger, and the guards must see an intent of a newer ngPost go.
    if (!run(db,
             QStringLiteral("DELETE FROM post_queue_intents WHERE intent_id=? OR queue_id=?"),
             { intent.intentId, intent.queueId },
             error))
        return false;
    return run(db,
               QStringLiteral("INSERT INTO post_queue_intents(intent_id, queue_id, target_post_id,"
                              "target_recipe_revision, active_run_id, state, created_at) "
                              "VALUES(?, ?, ?, ?, ?, ?, ?)"),
               { intent.intentId,
                 intent.queueId,
                 intent.targetPostId,
                 static_cast<qint64>(intent.targetRecipeRevision),
                 intent.activeRunId,
                 intent.state == PostNowIntent::State::Switching ? QStringLiteral("switching")
                                                                 : QStringLiteral("pending"),
                 _now() },
               error);
}

// --- reading ---------------------------------------------------------------------------------

namespace
{

bool readArtifacts(QSqlDatabase &db, QueueEntry &e, const QString &currentId, QString *error)
{
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "SELECT artifact_set_id, generation, recipe_revision, bytes, root, state, retained "
        "FROM post_artifact_sets WHERE post_id=? ORDER BY generation"));
    q.addBindValue(e.postId);
    if (!q.exec()) {
        if (error)
            *error = q.lastError().text();
        return false;
    }
    while (q.next()) {
        const ArtifactSetRef set{ q.value(0).toString(),
                                  q.value(1).toInt(),
                                  static_cast<quint64>(q.value(2).toLongLong()),
                                  q.value(3).toLongLong(),
                                  q.value(4).toString() };
        e.lastGeneration = std::max(e.lastGeneration, set.generation);
        if (set.id == currentId)
            e.artifacts = set;
        else if (q.value(6).toInt() != 0 && q.value(5).toString() == QStringLiteral("invalidated"))
            e.retainedSets << set;
    }
    // A row that could not be fetched ends the loop as the last one would.
    if (q.lastError().isValid()) {
        if (error)
            *error = q.lastError().text();
        return false;
    }
    return true;
}

QueueEntry entryFromRow(const QSqlQuery &q, const QString &queueId)
{
    QueueEntry e;
    e.postId = q.value(0).toLongLong();
    e.runId = q.value(1).toString();
    e.runNo = q.value(2).toInt();
    e.queueId = queueId;
    e.domain = q.value(3).toString() == QStringLiteral("deferred") ? Domain::Deferred
                                                                   : Domain::Session;
    parseOrigin(q.value(4).toString(), e.origin);
    e.tabNumber = q.value(5).toInt();
    e.held = q.value(6).toInt() != 0;
    if (!q.value(7).isNull())
        e.blocked = {
            q.value(7).toString(),
            QJsonDocument::fromJson(q.value(8).toString().toUtf8()).object().toVariantMap()
        };
    parseLifecycle(q.value(9).toString(), e.lifecycle);
    e.recipeRevision = static_cast<quint64>(q.value(10).toLongLong());
    e.transferManifestEngaged = q.value(11).toInt() != 0;
    e.unsettledSourceJournal = q.value(12).toInt() != 0;
    e.sourceBytes = q.value(14).toLongLong();
    const auto decoded = optionscodec::decode(
        QJsonDocument::fromJson(q.value(15).toString().toUtf8()).object());
    if (decoded.ok())
        e.options = decoded.options;
    else
        e.blocked = { QStringLiteral("options_unreadable"),
                      { { QStringLiteral("error"), decoded.error } } };
    e.enqueuedAt = QDateTime::fromString(q.value(16).toString(), Qt::ISODate);
    e.options.job.rarPass = q.value(17).toString();
    e.name = QFileInfo(e.options.job.nzbFilePath).completeBaseName();
    return e;
}

} // namespace

std::optional<QueueSnapshot> PostHistoryStore::loadQueueSnapshot(const QString &queueId,
                                                                 QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    // One read transaction: entries, orders and intent as one commit left them.
    if (!db.isOpen() || !db.transaction()) {
        if (error && db.isOpen())
            *error = db.lastError().text();
        return std::nullopt;
    }
    const auto read = _readQueueSnapshot(db, queueId, error);
    db.rollback(); // nothing written
    return read;
}

std::optional<QueueSnapshot> PostHistoryStore::_readQueueSnapshot(QSqlDatabase &db,
                                                                  const QString &queueId,
                                                                  QString *error)
{
    QueueSnapshot snapshot;
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "SELECT q.post_id, q.run_id, r.run_no, q.restore_state, q.origin, q.tab_number, q.held,"
        "q.blocked_reason, q.blocked_params_json, q.stage, q.recipe_revision,"
        "COALESCE(i.transfer_manifest_complete, 0),"
        "EXISTS(SELECT 1 FROM post_source_moves m WHERE m.post_id=q.post_id AND m.state <> "
        "'restored'),"
        "q.current_artifact_set_id, q.source_bytes, q.options_json, q.enqueued_at, CASE WHEN "
        "p.password_stored=1 THEN p.rar_pass END "
        "FROM post_queue q JOIN posts p ON p.id = q.post_id LEFT JOIN post_info i ON i.post_id = "
        "q.post_id "
        "LEFT JOIN post_runs r ON r.run_id = q.run_id WHERE q.queue_id=? "
        "ORDER BY q.restore_state DESC, q.position, q.post_id"));
    q.addBindValue(queueId);
    if (!q.exec()) {
        _setQueryError(error, q);
        return std::nullopt;
    }
    while (q.next()) {
        QueueEntry e = entryFromRow(q, queueId);
        if (!readArtifacts(db, e, q.value(13).toString(), error))
            return std::nullopt;
        snapshot.orders[e.domain] << e.postId; // the order the rows were read in
        snapshot.entries << e;
    }
    // A row that could not be fetched ends each loop as the last one would.
    if (q.lastError().isValid()) {
        _setQueryError(error, q);
        return std::nullopt;
    }
    QSqlQuery revisions(db);
    revisions.prepare(QStringLiteral(
        "SELECT restore_state, order_revision FROM post_queue_orders WHERE queue_id=?"));
    revisions.addBindValue(queueId);
    if (!revisions.exec()) {
        _setQueryError(error, revisions);
        return std::nullopt;
    }
    while (revisions.next())
        snapshot.orderRevisions.insert(revisions.value(0).toString() == QStringLiteral("deferred")
                                           ? Domain::Deferred
                                           : Domain::Session,
                                       static_cast<quint64>(revisions.value(1).toLongLong()));
    if (revisions.lastError().isValid()) {
        _setQueryError(error, revisions);
        return std::nullopt;
    }
    QSqlQuery intent(db);
    intent.prepare(QStringLiteral(
        "SELECT intent_id, target_post_id, target_recipe_revision, active_run_id, state "
        "FROM post_queue_intents WHERE queue_id=?"));
    intent.addBindValue(queueId);
    if (!intent.exec()) {
        _setQueryError(error, intent);
        return std::nullopt;
    }
    if (intent.next()) {
        PostNowIntent found;
        found.intentId = intent.value(0).toString();
        found.queueId = queueId;
        found.targetPostId = intent.value(1).toLongLong();
        found.targetRecipeRevision = static_cast<quint64>(intent.value(2).toLongLong());
        found.activeRunId = intent.value(3).toString();
        found.state = intent.value(4).toString() == QStringLiteral("switching")
            ? PostNowIntent::State::Switching
            : PostNowIntent::State::Pending;
        snapshot.intent = found;
    }
    if (intent.lastError().isValid()) {
        _setQueryError(error, intent);
        return std::nullopt;
    }
    return snapshot;
}

QHash<QString, int> PostHistoryStore::queueIds(QString *error)
{
    QHash<QString, int> ids;
    if (!initialize(error))
        return ids;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT queue_id, COUNT(*) FROM post_queue GROUP BY queue_id"))) {
        _setQueryError(error, q);
        return ids;
    }
    while (q.next())
        ids.insert(q.value(0).toString(), q.value(1).toInt());
    return ids;
}

namespace
{

//! The lists of a history and the owners each one's posts name, as read.
struct QueueLists
{
    QList<queue::ForeignQueue> queues;
    QList<QSet<QString>> owners;
};

//! Every list but @p localQueueId and the posts of @p ownerId (empty: all of
//! them), in the caller's read transaction. Display columns only.
bool readQueueLists(QSqlDatabase &db,
                    const QString &localQueueId,
                    const QString &ownerId,
                    QueueLists *lists,
                    QSqlQuery *q)
{
    *q = QSqlQuery(db);
    q->prepare(QStringLiteral(
        "SELECT q.queue_id, q.restore_state, q.post_id, q.stage, q.origin, q.held,"
        "COALESCE(q.blocked_reason, ''), q.source_bytes, q.enqueued_at, p.nzb_name,"
        "COALESCE(p.owner_id, ''), q.blocked_params_json "
        "FROM post_queue q JOIN posts p ON p.id = q.post_id "
        "WHERE q.queue_id <> ? AND (? = '' OR p.owner_id IS NULL OR p.owner_id <> ?) "
        "ORDER BY q.queue_id, q.restore_state DESC, q.position, q.post_id"));
    // Never NULL: a NULL would make each comparison unknown (review 134.6).
    const QString local = localQueueId.isNull() ? QStringLiteral("") : localQueueId;
    const QString owner = ownerId.isNull() ? QStringLiteral("") : ownerId;
    q->addBindValue(local);
    q->addBindValue(owner);
    q->addBindValue(owner);
    if (!q->exec())
        return false;
    QList<queue::ForeignQueue> &queues = lists->queues;
    while (q->next()) {
        const bool deferred = q->value(1).toString() == QLatin1String("deferred");
        if (queues.isEmpty() || queues.last().queueId != q->value(0).toString()
            || queues.last().deferred != deferred) {
            queue::ForeignQueue list;
            list.queueId = q->value(0).toString();
            list.deferred = deferred;
            queues << list;
            lists->owners << QSet<QString>{};
        }
        queue::ForeignRow row;
        row.postId = q->value(2).toLongLong();
        row.rank = static_cast<int>(queues.last().rows.size()) + 1;
        row.stage = q->value(3).toString();
        row.origin = q->value(4).toString();
        row.held = q->value(5).toInt() == 1;
        row.block.code = q->value(6).toString();
        row.block.params =
            QJsonDocument::fromJson(q->value(11).toString().toUtf8()).object().toVariantMap();
        row.blocked = row.block.isBlocked();
        row.sourceBytes = q->value(7).toLongLong();
        row.enqueuedAt = QDateTime::fromString(q->value(8).toString(), Qt::ISODate);
        row.name = q->value(9).toString();
        queues.last().rows << row;
        lists->owners.last() << q->value(10).toString();
    }
    return !q->lastError().isValid();
}

//! Whether the database at @p path is in WAL mode, as its header tells: in the
//! other mode, a crash leaves pages written that only its journal takes back.
bool inWalMode(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) && file.read(20).mid(18) == QByteArray("\2\2", 2);
}

//! The content of a file, or empty when it cannot be read.
QByteArray digestOf(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha1);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? hash.result() : QByteArray();
}

//! What each owner's lock file tells, after the read, never taking it: a claim
//! at another instance's start must find it as it is (review 134.1). Looked at
//! once per owner and read, its lists alike (review 137.1).
void tellOwners(const QString &dbPath, QueueLists *lists)
{
    using Owner = queue::ForeignQueue::Owner;
    QHash<QString, Owner> told;
    for (int i = 0; i < lists->queues.size(); ++i) {
        const QSet<QString> &owners = lists->owners.at(i);
        Owner &owner = lists->queues[i].owner;
        owner = Owner::Unknown; // several, or mixed
        if (owners.size() != 1)
            continue;
        const QString holder = *owners.cbegin();
        if (holder.isEmpty()) {
            owner = Owner::Nobody;
            continue;
        }
        lists->queues[i].ownerId = holder;
        if (!told.contains(holder)) {
            const auto vitality = queue::OwnerLock::peek(dbPath, holder);
            told.insert(holder,
                        vitality == queue::OwnerLock::Vitality::Alive      ? Owner::Alive
                            : vitality == queue::OwnerLock::Vitality::Dead ? Owner::Ended
                                                                           : Owner::Unknown);
        }
        owner = told.value(holder);
    }
}

} // namespace

std::optional<QList<queue::ForeignQueue>> PostHistoryStore::foreignQueues(
    const QString &localQueueId,
    QString *error)
{
    // Read only: the connection the history opened, as it is. One not open,
    // never opened yet or closed since, is not opened here, which could write
    // its schema or run its PRAGMAs (reviews 134.3, 135.3).
    QSqlDatabase db;
    if (_initialized && _initializedDbPath == _dbPath && QSqlDatabase::contains(_connectionName()))
        db = QSqlDatabase::database(_connectionName(), false);
    if (!db.isOpen()) {
        if (error)
            *error = QStringLiteral("the history is not open");
        return std::nullopt;
    }
    // One read transaction: every list as one commit left it.
    if (!db.transaction()) {
        if (error)
            *error = db.lastError().text();
        return std::nullopt;
    }
    QueueLists lists;
    QSqlQuery q(db);
    const bool readWhole = readQueueLists(db, localQueueId, _ownerId, &lists, &q);
    if (!readWhole)
        _setQueryError(error, q);
    q.finish();
    db.rollback(); // nothing written
    if (!readWhole)
        return std::nullopt;
    tellOwners(_dbPath, &lists);
    return lists.queues;
}

std::optional<queue::QueueListing> PostHistoryStore::readAllQueues(const QString &configured,
                                                                   QString *error)
{
    if (configured.isEmpty() || configured == QLatin1String(":memory:"))
        return queue::QueueListing{}; // no history is kept
    // As initialize() refuses it.
    if (configured.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        if (error)
            *error = QStringLiteral("POST_DB must be a file path, not an SQLite URI: %1")
                         .arg(configured);
        return std::nullopt;
    }
    // Absent for sure, not merely out of reach: as the system reads the name,
    // like SQLite, "link/.." included. A link leading nowhere is absent too.
    std::error_code unread;
    const auto found = std::filesystem::status(QFileInfo(configured).filesystemFilePath(), unread);
    if (found.type() == std::filesystem::file_type::not_found)
        return queue::QueueListing{};
    const std::optional<QString> file = _existingDatabaseFile(configured, error);
    if (!file)
        return std::nullopt;

    // A history in WAL mode no one has open has no "-wal" file, and reading it
    // as any other would leave one: read as a file nobody writes, kept only if
    // nobody did meanwhile, to the byte; the ordinary way otherwise. Not over a
    // network share, whose server an SQLite URI cannot name.
    const auto open = [&file] { return QFileInfo::exists(*file + QStringLiteral("-wal")); };
    if (!open() && !QDir::fromNativeSeparators(*file).startsWith(QLatin1String("//"))) {
        const QByteArray before = digestOf(*file); // first: its mode is in it too
        if (!before.isEmpty() && inWalMode(*file)) {
            const auto read = _readListing(*file, true, nullptr);
            if (read && digestOf(*file) == before && !open())
                return read;
        }
    }
    return _readListing(*file, false, error);
}

std::optional<queue::QueueListing> PostHistoryStore::_readListing(const QString &file,
                                                                  bool unshared,
                                                                  QString *error)
{
    QueueLists lists;
    bool readWhole = false;
    const QString name = QStringLiteral("ngpost_queue_list_%1")
                             .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        QString options = QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000");
        if (unshared)
            options += QStringLiteral(";QSQLITE_OPEN_URI");
        db.setConnectOptions(options);
        db.setDatabaseName(unshared ? QString::fromLatin1(QUrl::fromLocalFile(file).toEncoded())
                                   + QStringLiteral("?immutable=1")
                                    : file);
        QSqlQuery q(db);
        // Its sort in memory. The version and the lists in one read
        // transaction: as one commit left them.
        const bool opened = db.open();
        if (opened)
            q = QSqlQuery(db);
        if (!opened || !q.exec(QStringLiteral("PRAGMA temp_store=MEMORY")) || !db.transaction()) {
            if (error)
                *error = db.lastError().isValid() ? db.lastError().text() : q.lastError().text();
        } else {
            SchemaStamp stamp;
            readWhole = _readSchemaStamp(db, &stamp, error) && _refuseFutureSchema(stamp, error);
            if (readWhole && stamp.version >= kQueueSchemaVersion) {
                readWhole = readQueueLists(db, {}, {}, &lists, &q);
                if (!readWhole)
                    _setQueryError(error, q);
            }
            q.finish();
            db.rollback();
        }
        q = QSqlQuery();
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    if (!readWhole)
        return std::nullopt;
    tellOwners(file, &lists);
    return queue::QueueListing{ file, lists.queues };
}

// --- ownership ---------------------------------------------------------------------------------

namespace
{

//! "owner_id IS NULL OR owner_id NOT IN (...)": the posts no live owner holds.
QString orphanFilter(const QStringList &liveOwners, const QString &column)
{
    if (liveOwners.isEmpty())
        return QStringLiteral("1=1");
    QStringList marks;
    for (int i = 0; i < liveOwners.size(); ++i)
        marks << QStringLiteral("?");
    return QStringLiteral("(%1 IS NULL OR %1 NOT IN (%2))")
        .arg(column, marks.join(QLatin1Char(',')));
}

QVariantList asValues(const QStringList &list)
{
    QVariantList values;
    for (const QString &s : list)
        values << s;
    return values;
}

} // namespace

bool PostHistoryStore::normalizeInterruptedPosts(const QStringList &liveOwners, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    // Nor what a newer ngPost left: its queue is its own to settle.
    const QString posts = orphanFilter(liveOwners, QStringLiteral("p.owner_id"))
        + QStringLiteral(" AND NOT ") + foreignPostSql(QStringLiteral("p"));
    const QVariantList owners = asValues(liveOwners);
    const QString files =
        QStringLiteral("SELECT f.id FROM post_files f JOIN posts p ON p.id = f.post_id WHERE ")
        + posts;
    const QString stopped = QStringLiteral("application stopped before confirmation");
    return run(db,
               QStringLiteral(
                   "UPDATE post_articles SET status='unknown', error=?, updated_at=datetime('now') "
                   "WHERE status='posting' AND file_id IN (%1)")
                   .arg(files),
               QVariantList{ stopped } + owners,
               error)
        && run(db,
               QStringLiteral(
                   "UPDATE post_article_attempts SET status='unknown', error=?, "
                   "finished_at=datetime('now') WHERE status='posting' AND file_id IN (%1)")
                   .arg(files),
               QVariantList{ stopped } + owners,
               error)
        && run(db,
               QStringLiteral(
                   "UPDATE posts SET status='cancelled', resume_state=NULL,"
                   "resume_reason='posting never started; nothing to resume',"
                   "finished_at=COALESCE(finished_at, datetime('now')) WHERE status='posting' "
                   "AND NOT EXISTS (SELECT 1 FROM post_files WHERE post_id=posts.id) "
                   "AND NOT EXISTS (SELECT 1 FROM post_queue WHERE post_id=posts.id) "
                   "AND id IN (SELECT p.id FROM posts p WHERE %1)")
                   .arg(posts),
               owners,
               error)
        && run(db,
               QStringLiteral(
                   "UPDATE posts SET status='resumable', resume_state='resumable',"
                   "resume_reason='application stopped while posting' WHERE status='posting' "
                   "AND EXISTS (SELECT 1 FROM post_files WHERE post_id=posts.id) "
                   "AND id IN (SELECT p.id FROM posts p WHERE %1)")
                   .arg(posts),
               owners,
               error);
}

bool PostHistoryStore::cleanupInvalidResumePosts(const QStringList &liveOwners, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    return run(db,
               QStringLiteral(
                   "UPDATE posts SET status='cancelled', resume_state=NULL,"
                   "resume_reason='posting never started; nothing to resume',"
                   "finished_at=COALESCE(finished_at, datetime('now'))"
                   " WHERE (status IN ('posting','resumable') OR resume_state='resumable')"
                   " AND NOT EXISTS (SELECT 1 FROM post_files WHERE post_id=posts.id)"
                   " AND NOT EXISTS (SELECT 1 FROM post_queue WHERE post_id=posts.id)"
                   " AND id IN (SELECT p.id FROM posts p WHERE %1 AND NOT %2)")
                   .arg(orphanFilter(liveOwners, QStringLiteral("p.owner_id")),
                        foreignPostSql(QStringLiteral("p"))),
               asValues(liveOwners),
               error);
}

bool PostHistoryStore::normalizeAcquiredPosts(bool ownToo, QString *error)
{
    if (ownToo && _ownerId.isEmpty()) {
        if (error)
            *error = QStringLiteral("not_owner: no session");
        return false;
    }
    // No session needed for what nobody holds: a command line run normalizes
    // it before it ever opens its queue.
    return _immediateTransaction([&](QSqlDatabase &db, QString *err, bool *) {
        // Out of any queue, and nobody's or this session's: the owner is read
        // in this very transaction, a post claimed meanwhile is never touched.
        const QString acquired =
            QStringLiteral(
                "SELECT p.id FROM posts p WHERE NOT EXISTS (SELECT 1 FROM post_queue q WHERE "
                "q.post_id=p.id) AND (p.owner_id IS NULL OR (? <> '' AND p.owner_id=?)) AND NOT ")
            + foreignPostSql(QStringLiteral("p"));
        const QString own = ownToo ? _ownerId : QString();
        const QVariantList owners{ own, own };
        const QString files =
            QStringLiteral("SELECT f.id FROM post_files f WHERE f.post_id IN (%1)").arg(acquired);
        const QString stopped = QStringLiteral("application stopped before confirmation");
        return run(db,
                   QStringLiteral("UPDATE post_articles SET status='unknown', error=?, "
                                  "updated_at=datetime('now') WHERE status='posting' AND file_id "
                                  "IN (%1)")
                       .arg(files),
                   QVariantList{ stopped } + owners,
                   err)
            && run(db,
                   QStringLiteral("UPDATE post_article_attempts SET status='unknown', error=?, "
                                  "finished_at=datetime('now') WHERE status='posting' AND "
                                  "file_id IN (%1)")
                       .arg(files),
                   QVariantList{ stopped } + owners,
                   err)
            && run(db,
                   QStringLiteral("UPDATE posts SET status='resumable', resume_state='resumable',"
                                  "resume_reason='application stopped while posting' WHERE "
                                  "status='posting' AND EXISTS (SELECT 1 FROM post_files WHERE "
                                  "post_id=posts.id) AND id IN (%1)")
                       .arg(acquired),
                   owners,
                   err)
            && run(db,
                   QStringLiteral(
                       "UPDATE posts SET status='cancelled', resume_state=NULL,"
                       "resume_reason='posting never started; nothing to resume',"
                       "finished_at=COALESCE(finished_at, datetime('now')) WHERE (status IN "
                       "('posting','resumable') OR resume_state='resumable') AND NOT EXISTS "
                       "(SELECT 1 FROM post_files WHERE post_id=posts.id) AND id IN (%1)")
                       .arg(acquired),
                   owners,
                   err);
    }, error);
}

//! @p ids appended, in their order, after what list (@p queueId, @p domain)
//! holds; its revision moves on, so that a view taken before is stale.
bool PostHistoryStore::_appendToQueue(QSqlDatabase &db,
                                      const QString &queueId,
                                      Domain domain,
                                      const QList<qint64> &ids,
                                      QString *error)
{
    if (ids.isEmpty())
        return true;
    QSqlQuery base(db);
    base.prepare(
        QStringLiteral("SELECT COALESCE(MAX(position) + 1, 0) FROM post_queue WHERE queue_id=? "
                       "AND restore_state=?"));
    base.addBindValue(queueId);
    base.addBindValue(restoreState(domain));
    if (!base.exec() || !base.next()) {
        _setQueryError(error, base);
        return false;
    }
    const int first = base.value(0).toInt();
    if (!ensureOrderRow(db, queueId, domain, error))
        return false;
    for (int i = 0; i < ids.size(); ++i)
        if (!run(db,
                 QStringLiteral("UPDATE post_queue SET queue_id=?, restore_state=?, position=? "
                                "WHERE post_id=?"),
                 { queueId, restoreState(domain), first + i, ids.at(i) },
                 error))
            return false;
    return run(db,
               QStringLiteral("UPDATE post_queue_orders SET order_revision=order_revision+1 "
                              "WHERE queue_id=? AND restore_state=?"),
               { queueId, restoreState(domain) },
               error);
}

int PostHistoryStore::claimQueue(const QString &fromQueueId,
                                 const QString &fromOwnerId,
                                 const QString &toQueueId,
                                 const QString &toOwnerId,
                                 Domain sessionDomain,
                                 QString *error,
                                 int *abandonedIntents)
{
    // For this store's own session only, from an owner that is not it.
    if (toOwnerId != _ownerId || fromOwnerId.isEmpty() || fromOwnerId == toOwnerId) {
        if (error)
            *error = QStringLiteral("not_owner: a queue is claimed for this session only");
        return -1;
    }
    int claimed = -1;
    const bool ok = _immediateWrite([&](QSqlDatabase &db, QString *err, bool *) {
        claimed = -1;
        // Appended only to a queue of this session's own entries.
        QSqlQuery target(db);
        target.prepare(QStringLiteral("SELECT COUNT(*) FROM post_queue q JOIN posts p ON "
                                      "p.id=q.post_id WHERE q.queue_id=? AND (p.owner_id IS NULL "
                                      "OR p.owner_id<>?)"));
        target.addBindValue(toQueueId);
        target.addBindValue(toOwnerId);
        if (!target.exec() || !target.next()) {
            _setQueryError(err, target);
            return false;
        }
        if (target.value(0).toInt() != 0) {
            if (err)
                *err = QStringLiteral("claim_conflict: queue %1 holds posts of another session")
                           .arg(toQueueId);
            return false;
        }
        // Every entry still the dead owner's: anything else was claimed or
        // changed meanwhile, and nothing of the lot is taken (lot C6.2).
        QSqlQuery q(db);
        q.prepare(QStringLiteral("SELECT q.post_id, q.restore_state, p.owner_id FROM post_queue "
                                 "q JOIN posts p ON p.id=q.post_id WHERE q.queue_id=? ORDER BY "
                                 "q.restore_state DESC, q.position, q.post_id"));
        q.addBindValue(fromQueueId);
        if (!q.exec()) {
            _setQueryError(err, q);
            return false;
        }
        QList<qint64> session;
        QList<qint64> deferred;
        while (q.next()) {
            if (q.value(2).toString() != fromOwnerId) {
                if (err)
                    *err = QStringLiteral("claim_conflict: post %1 of %2 is not %3's")
                               .arg(q.value(0).toLongLong())
                               .arg(fromQueueId, fromOwnerId);
                return false;
            }
            (q.value(1).toString() == QStringLiteral("deferred") ? deferred : session)
                << q.value(0).toLongLong();
        }
        if (q.lastError().isValid()) {
            _setQueryError(err, q);
            return false;
        }
        // A deferred entry stays deferred; the session ones go where asked.
        if (!_appendToQueue(db, toQueueId, sessionDomain, session, err)
            || !_appendToQueue(db, toQueueId, Domain::Deferred, deferred, err))
            return false;
        // Only the posts of this lot change hands, each of them exactly once.
        for (qint64 id : session + deferred) {
            int rows = 0;
            if (!run(db,
                     QStringLiteral("UPDATE posts SET owner_id=? WHERE id=? AND owner_id=?"),
                     { toOwnerId, id, fromOwnerId },
                     err,
                     &rows))
                return false;
            if (rows != 1) {
                if (err)
                    *err = QStringLiteral("claim_conflict: post %1").arg(id);
                return false;
            }
        }
        int intents = 0;
        if (!run(db,
                 QStringLiteral("DELETE FROM post_queue_intents WHERE queue_id=?"),
                 { fromQueueId },
                 err,
                 &intents)
            || !run(db,
                    QStringLiteral("DELETE FROM post_queue_orders WHERE queue_id=?"),
                    { fromQueueId },
                    err))
            return false;
        claimed = static_cast<int>(session.size() + deferred.size());
        if (abandonedIntents)
            *abandonedIntents = intents; // said by the start that took the lot over
        return true;
    }, error);
    return ok ? claimed : -1;
}

//! SQL condition on posts out of any queue: something of it is still to
//! recover, a source aside or a set whose files cannot be trusted or must
//! still go (a tool not proven stopped, a preparation never finished, a set
//! let go of or posted, kept by nobody, that no resume can need any more: its
//! post posted whole, or never transferred anything). A set keepRar keeps is
//! not, nor archives a resume still posts (a resume lets its set go but posts
//! its files), nor a posted set an earlier build wrote, whose keepRar choice
//! was never recorded.
QString PostHistoryStore::needsRecovery()
{
    return QStringLiteral(
        "(EXISTS (SELECT 1 FROM post_source_moves m WHERE m.post_id=posts.id AND m.state IN "
        "('planned','moved','blocked')) OR EXISTS (SELECT 1 FROM post_artifact_sets s WHERE "
        "s.post_id=posts.id AND s.state<>'discarded' AND (s.tool_state NOT IN "
        "('idle','stopped_verified') OR (s.retained=0 AND s.retention_known=1 AND (s.state="
        "'preparing' OR (s.state IN ('invalidated','verified') AND (posts.status='success' OR "
        "NOT EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=posts.id))))))))");
}

int PostHistoryStore::claimOrphanPosts(const QString &fromOwnerId,
                                       const QString &toOwnerId,
                                       QString *error)
{
    if (toOwnerId != _ownerId || fromOwnerId.isEmpty() || fromOwnerId == toOwnerId) {
        if (error)
            *error = QStringLiteral("not_owner: posts are claimed for this session only");
        return -1;
    }
    int claimed = -1;
    const bool ok = _immediateWrite([&](QSqlDatabase &db, QString *err, bool *) {
        // Out of any queue, what is still to recover follows the claim.
        int rows = 0;
        if (!run(db,
                 QStringLiteral("UPDATE posts SET owner_id=? WHERE owner_id=? AND NOT EXISTS "
                                "(SELECT 1 FROM post_queue q WHERE q.post_id=posts.id) AND %1 "
                                "AND NOT %2")
                     .arg(needsRecovery(), foreignPostSql(QStringLiteral("posts"))),
                 { toOwnerId, fromOwnerId },
                 err,
                 &rows))
            return false;
        // The rest is nobody's, and lets its places go with its owner, as the
        // end of its local work would have (a crash after F3, say). What a
        // newer ngPost left stays as it is, its places with it.
        const QString rest = QStringLiteral("owner_id=? AND NOT EXISTS (SELECT 1 FROM post_queue "
                                            "q WHERE q.post_id=posts.id) AND NOT ")
            + foreignPostSql(QStringLiteral("posts"));
        const auto released = _stringsIn(db,
                                         QStringLiteral("SELECT id FROM posts WHERE ") + rest,
                                         { fromOwnerId },
                                         err);
        if (!released
            || !run(db,
                    QStringLiteral("UPDATE posts SET owner_id=NULL WHERE ") + rest,
                    { fromOwnerId },
                    err))
            return false;
        for (const QString &id : *released)
            if (!_releaseDestination(db, id.toLongLong(), err))
                return false;
        claimed = rows;
        return true;
    }, error);
    return ok ? claimed : -1;
}

int PostHistoryStore::claimOwnerlessPosts(const QString &toOwnerId, QString *error)
{
    if (toOwnerId != _ownerId || toOwnerId.isEmpty()) {
        if (error)
            *error = QStringLiteral("not_owner: posts are claimed for this session only");
        return -1;
    }
    int claimed = -1;
    const bool ok = _immediateWrite([&](QSqlDatabase &db, QString *err, bool *) {
        // Let go by their session while something of them was still to
        // recover: taken by one session, the first to ask.
        int rows = 0;
        if (!run(db,
                 QStringLiteral("UPDATE posts SET owner_id=? WHERE owner_id IS NULL AND NOT "
                                "EXISTS (SELECT 1 FROM post_queue q WHERE q.post_id=posts.id) "
                                "AND %1 AND NOT %2")
                     .arg(needsRecovery(), foreignPostSql(QStringLiteral("posts"))),
                 { toOwnerId },
                 err,
                 &rows))
            return false;
        claimed = rows;
        return true;
    }, error);
    return ok ? claimed : -1;
}

std::optional<QList<qint64>> PostHistoryStore::postsToRecover(QString *error)
{
    if (_ownerId.isEmpty()) {
        if (error)
            *error = QStringLiteral("not_owner: no session");
        return std::nullopt;
    }
    const auto ids = _strings(QStringLiteral("SELECT id FROM posts WHERE owner_id=? AND (EXISTS "
                                             "(SELECT 1 FROM post_queue q WHERE "
                                             "q.post_id=posts.id) OR %1) AND NOT %2 ORDER BY id")
                                  .arg(needsRecovery(), foreignPostSql(QStringLiteral("posts"))),
                              { _ownerId },
                              error);
    if (!ids)
        return std::nullopt;
    QList<qint64> posts;
    for (const QString &id : *ids)
        posts << id.toLongLong();
    return posts;
}

//! SQL condition on a set s of a post p: its files may go. None of the
//! post's sources still away; its tool proven stopped; kept by nobody, as
//! keepRar is known to have said; and either never finished, or no longer
//! needed by any resume (lot C6.3).
QString PostHistoryStore::cleanableSet()
{
    return QStringLiteral(
        "NOT EXISTS (SELECT 1 FROM post_source_moves m WHERE m.post_id=s.post_id AND m.state IN "
        "('planned','moved','blocked')) AND s.state<>'discarded' AND s.tool_state IN "
        "('idle','stopped_verified') AND s.retained=0 AND s.retention_known=1 AND "
        "(s.state='preparing' OR (s.state IN ('invalidated','verified') AND (p.status='success' "
        "OR NOT EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=p.id))))");
}

std::optional<QStringList> PostHistoryStore::cleanableSets(qint64 postId, QString *error)
{
    // This session's post, and not what a queued entry stands on (C6.4
    // decides for that one).
    return _strings(
        QStringLiteral(
            "SELECT s.artifact_set_id FROM post_artifact_sets s JOIN posts p ON p.id=s.post_id "
            "WHERE s.post_id=? AND p.owner_id=? AND %1 AND NOT EXISTS (SELECT 1 FROM post_queue q "
            "WHERE q.post_id=s.post_id AND q.current_artifact_set_id=s.artifact_set_id) "
            "ORDER BY s.generation")
            .arg(cleanableSet()),
        { postId, _ownerId },
        error);
}

namespace
{
//! Sets kept for a keepRar no build recorded, no entry standing on them.
const char kUnknownRetention[] = "s.state<>'discarded' AND s.retained=0 AND s.retention_known=0 "
                                 "AND NOT EXISTS (SELECT 1 FROM post_queue q WHERE "
                                 "q.post_id=s.post_id AND q.current_artifact_set_id="
                                 "s.artifact_set_id)";
} // namespace

std::optional<int> PostHistoryStore::setsOfUnknownRetention(qint64 postId, QString *error)
{
    const auto ids = _strings(QStringLiteral("SELECT s.artifact_set_id FROM post_artifact_sets s "
                                             "WHERE s.post_id=? AND %1")
                                  .arg(QLatin1String(kUnknownRetention)),
                              { postId },
                              error);
    if (!ids)
        return std::nullopt;
    return static_cast<int>(ids->size());
}

std::optional<PostHistoryStore::DeliverableFacts>
PostHistoryStore::deliverableFacts(qint64 postId, const QString &runId, QString *error)
{
    // A posted article no NZB can name (its Message-ID lost) breaks it too.
    const auto row = _strings(
        QStringLiteral("SELECT COALESCE(i.transfer_manifest_complete, 0) || ':' || EXISTS (SELECT "
                       "1 FROM post_articles a JOIN post_files f ON f.id=a.file_id WHERE "
                       "f.post_id=p.id AND a.status='posted') || ':' || EXISTS (SELECT 1 FROM "
                       "post_articles a JOIN post_files f ON f.id=a.file_id WHERE f.post_id=p.id "
                       "AND a.status='posted' AND COALESCE(a.msg_id, '')='') || ':' || COALESCE("
                       "(SELECT r.result FROM post_runs r WHERE r.run_id=? AND r.post_id=p.id), "
                       "'') || ':' || NOT EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=p.id "
                       "AND (SELECT COUNT(*) FROM post_articles a WHERE a.file_id=f.id AND "
                       "a.status='posted')<f.total_articles) FROM posts p LEFT JOIN post_info i "
                       "ON i.post_id=p.id WHERE p.id=?"),
        { runId, postId },
        error);
    if (!row)
        return std::nullopt;
    if (row->isEmpty()) {
        if (error)
            *error = QStringLiteral("history post %1 was not found").arg(postId);
        return std::nullopt;
    }
    DeliverableFacts facts;
    facts.engaged = row->first().section(QLatin1Char(':'), 0, 0) == QLatin1String("1");
    facts.posted = row->first().section(QLatin1Char(':'), 1, 1) == QLatin1String("1");
    const auto intact = manifestIntact(postId, error);
    if (!intact)
        return std::nullopt;
    facts.intact = *intact && row->first().section(QLatin1Char(':'), 2, 2) != QLatin1String("1");
    facts.result = row->first().section(QLatin1Char(':'), 3, 3);
    facts.complete = row->first().section(QLatin1Char(':'), 4, 4) == QLatin1String("1");
    return facts;
}

std::optional<int> PostHistoryStore::unknownRetentionSets(QString *error)
{
    const auto ids = _strings(QStringLiteral("SELECT s.artifact_set_id FROM post_artifact_sets s "
                                             "JOIN posts p ON p.id=s.post_id WHERE (p.owner_id "
                                             "IS NULL OR p.owner_id=?) AND %1")
                                  .arg(QLatin1String(kUnknownRetention)),
                              { _ownerId },
                              error);
    if (!ids)
        return std::nullopt;
    return static_cast<int>(ids->size());
}

bool PostHistoryStore::releaseIfRecovered(qint64 postId, bool *released, QString *error)
{
    *released = false;
    bool freed = false;
    const bool ok = _immediateWrite([&](QSqlDatabase &db, QString *err, bool *) {
        // Out of any queue, this session's, and nothing of it left to recover:
        // nobody's again, its places let go with it, as after its local work.
        freed = false;
        int rows = 0;
        if (!run(db,
                 QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=? AND owner_id=? AND "
                                "NOT EXISTS (SELECT 1 FROM post_queue q WHERE q.post_id=posts.id) "
                                "AND NOT %1")
                     .arg(needsRecovery()),
                 { postId, _ownerId },
                 err,
                 &rows))
            return false;
        freed = rows == 1;
        return !freed || _releaseDestination(db, postId, err);
    }, error);
    // Said only once committed.
    *released = ok && freed;
    return ok;
}

std::optional<QStringList> PostHistoryStore::historyOwners(QString *error)
{
    return _strings(QStringLiteral("SELECT DISTINCT owner_id FROM posts WHERE owner_id IS NOT "
                                   "NULL ORDER BY owner_id"),
                    {},
                    error);
}

std::optional<QList<PostHistoryStore::HeldArtifactSet>> PostHistoryStore::heldArtifactSets(
    QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    // Its size only once verified: 0 is what any other set says, measured or not.
    q.prepare(QStringLiteral("SELECT s.artifact_set_id, s.post_id, COALESCE(p.owner_id, ''), "
                             "s.root, s.state, CASE WHEN s.state='verified' THEN s.bytes END FROM "
                             "post_artifact_sets s JOIN posts p ON p.id=s.post_id WHERE "
                             "s.state<>'discarded' ORDER BY s.post_id, s.generation"));
    if (!q.exec()) {
        _setQueryError(error, q);
        return std::nullopt;
    }
    QList<HeldArtifactSet> sets;
    while (q.next())
        sets << HeldArtifactSet{
            q.value(0).toString(),
            q.value(1).toLongLong(),
            q.value(2).toString(),
            q.value(3).toString(),
            q.value(4).toString(),
            q.value(5).isNull() ? std::nullopt : std::optional(q.value(5).toLongLong())
        };
    // Cut short: never taken for all of them (a budget would think it free).
    if (q.lastError().isValid()) {
        _setQueryError(error, q);
        return std::nullopt;
    }
    return sets;
}

std::optional<QString> PostHistoryStore::queueFirstEnqueued(const QString &queueId, QString *error)
{
    const auto first = _strings(QStringLiteral("SELECT COALESCE(MIN(enqueued_at), '') FROM "
                                               "post_queue WHERE queue_id=?"),
                                { queueId },
                                error);
    if (!first)
        return std::nullopt;
    return first->value(0);
}

std::optional<QStringList> PostHistoryStore::queuesOwnedBy(const QString &ownerId, QString *error)
{
    // A queue holding a post of a newer ngPost is left to it, whole: every
    // entry of it counts as that ngPost's (foreignPostSql).
    return _strings(QStringLiteral("SELECT DISTINCT q.queue_id FROM post_queue q JOIN posts p ON "
                                   "p.id=q.post_id WHERE p.owner_id=? AND NOT %1 ORDER BY "
                                   "q.queue_id")
                        .arg(foreignPostSql(QStringLiteral("p"))),
                    { ownerId },
                    error);
}

std::optional<QStringList> PostHistoryStore::_strings(const QString &sql,
                                                      const QVariantList &values,
                                                      QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    return _stringsIn(db, sql, values, error);
}

std::optional<QStringList> PostHistoryStore::_stringsIn(QSqlDatabase &db,
                                                        const QString &sql,
                                                        const QVariantList &values,
                                                        QString *error)
{
    QSqlQuery q(db);
    q.prepare(sql);
    for (const QVariant &value : values)
        q.addBindValue(value);
    if (!q.exec()) {
        _setQueryError(error, q);
        return std::nullopt;
    }
    QStringList strings;
    while (q.next())
        strings << q.value(0).toString();
    if (q.lastError().isValid()) {
        _setQueryError(error, q);
        return std::nullopt;
    }
    return strings;
}
