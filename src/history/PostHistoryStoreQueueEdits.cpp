// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The queues left in the history, changed by the command line (plan_queue.md
// §7, lot C8c). One transaction reads every queue again, checks all that is
// asked, then takes the queues over and changes them: a refusal leaves the
// history as it was, owners included. No tool, no file, no article is touched.
//
//========================================================================

#include "history/PostHistoryStore.h"

#include "history/PostHistorySql.h"
#include "queue/QueueEdits.h"

#include <QHash>
#include <QMap>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>

#include <algorithm>
#include <optional>
#include <tuple>

using namespace queue;
using historysql::run;
using Report = QueueEditReport;

//! A post of a queue left behind, and how far its run went.
struct PostHistoryStore::LeftEntry
{
    qint64 postId = 0;
    bool deferred = false;
    bool resultRecorded = false;
    QString finalization;
    QString enqueuedAt;
};

//! A queue left behind, in order, and why it may not be changed, if so.
struct PostHistoryStore::LeftQueue
{
    QList<LeftEntry> entries;
    std::optional<Report::Reason> kept;
};

namespace
{

//! Whether @p sql, on post @p postId, finds a row.
std::optional<bool> holds(QSqlDatabase &db, const QString &sql, qint64 postId, QString *error)
{
    QSqlQuery q(db);
    q.prepare(sql);
    q.addBindValue(postId);
    const bool found = q.exec() && q.next();
    if (!q.lastError().isValid())
        return found;
    // Never taken for a row that is not there.
    if (error)
        *error = q.lastError().text();
    return std::nullopt;
}

} // namespace

std::optional<QStringList> PostHistoryStore::queueOwners(const QList<qint64> &posts, QString *error)
{
    QStringList ids;
    for (const qint64 id : posts)
        ids << QString::number(id);
    // Of every post of their queues: a queue may be changed only whole.
    const QString only = posts.isEmpty()
        ? QString()
        : QStringLiteral(" AND q.queue_id IN (SELECT queue_id FROM post_queue WHERE post_id IN "
                         "(%1))")
              .arg(ids.join(QLatin1Char(',')));
    return _strings(QStringLiteral("SELECT DISTINCT p.owner_id FROM post_queue q JOIN posts p ON "
                                   "p.id=q.post_id WHERE p.owner_id IS NOT NULL%1 ORDER BY "
                                   "p.owner_id")
                        .arg(only),
                    {},
                    error);
}

bool PostHistoryStore::editLeftQueues(const QueueEdit &edit,
                                      const QStringList &gone,
                                      const QStringList &alive,
                                      Report *report,
                                      QString *error)
{
    return _immediateWrite([&](QSqlDatabase &db, QString *err, bool *) {
        *report = {};
        QMap<QString, LeftQueue> queues;
        if (!_readLeftQueues(db, gone, alive, &queues, err))
            return false;
        // Everything asked checked first, as the history is now.
        QHash<qint64, QString> queueOf;
        for (auto it = queues.cbegin(); it != queues.cend(); ++it)
            for (const LeftEntry &entry : it->entries)
                queueOf.insert(entry.postId, it.key());
        const auto refuse = [report](Report::Refusal refusal, qint64 post) {
            report->refusal = refusal;
            report->post = post;
            return false;
        };
        for (const qint64 id : edit.ids)
            if (!queueOf.contains(id))
                return refuse(Report::Refusal::UnknownPost, id);
        for (const qint64 id : edit.ids) {
            const QString queueId = queueOf.value(id);
            const auto &kept = queues[queueId].kept;
            if (!kept)
                continue;
            report->left << Report::Left{ queueId, *kept };
            return refuse(Report::Refusal::QueueLeft, id);
        }
        if (edit.move)
            return _moveLeftEntry(db,
                                  edit,
                                  queueOf.value(edit.ids.first()),
                                  queues.value(queueOf.value(edit.ids.first())),
                                  report,
                                  err);
        for (auto it = queues.cbegin(); it != queues.cend(); ++it) {
            if (it->kept) {
                if (edit.all)
                    report->left << Report::Left{ it.key(), *it->kept };
                continue;
            }
            if (!_dropLeftEntries(db, edit, it.key(), it.value(), report, err))
                return false;
        }
        return true;
    }, error);
}

bool PostHistoryStore::takeLeftQueues(const QStringList &gone,
                                      const QStringList &alive,
                                      const QString &toQueueId,
                                      LeftQueuesTaken *taken,
                                      QString *error)
{
    //! A queue's session list, or what it set aside.
    struct LeftList
    {
        QString first; //!< when its first post was enqueued
        QString queueId;
        bool deferred = false;
        QList<qint64> posts;
    };
    return _immediateWrite([&](QSqlDatabase &db, QString *err, bool *) {
        *taken = {};
        QMap<QString, LeftQueue> queues;
        if (!_readLeftQueues(db, gone, alive, &queues, err))
            return false;
        QList<LeftList> lists;
        for (auto it = queues.cbegin(); it != queues.cend(); ++it) {
            if (it->kept) {
                taken->left << Report::Left{ it.key(), *it->kept };
                continue;
            }
            for (const LeftEntry &entry : it->entries) {
                if (lists.isEmpty() || lists.last().queueId != it.key()
                    || lists.last().deferred != entry.deferred)
                    lists << LeftList{ entry.enqueuedAt, it.key(), entry.deferred, {} };
                lists.last().first = std::min(lists.last().first, entry.enqueuedAt);
                lists.last().posts << entry.postId;
            }
            if (!_takeLeftQueue(db, it.key(), *it, err))
                return false;
            ++taken->queues;
        }
        std::sort(lists.begin(), lists.end(), [](const LeftList &a, const LeftList &b) {
            return std::tie(a.first, a.queueId, a.deferred)
                < std::tie(b.first, b.queueId, b.deferred);
        });
        for (const LeftList &list : std::as_const(lists)) {
            if (!_appendToQueue(db, toQueueId, Domain::Session, list.posts, err))
                return false;
            taken->posts << list.posts;
        }
        for (auto it = queues.cbegin(); it != queues.cend(); ++it) {
            int intents = 0;
            if (it->kept)
                continue;
            if (!run(db,
                     QStringLiteral("DELETE FROM post_queue_intents WHERE queue_id=?"),
                     { it.key() },
                     err,
                     &intents)
                || !run(db,
                        QStringLiteral("DELETE FROM post_queue_orders WHERE queue_id=?"),
                        { it.key() },
                        err))
                return false;
            taken->abandonedIntents += intents;
        }
        return true;
    }, error);
}

std::optional<QHash<qint64, QString>> PostHistoryStore::postStatuses(const QList<qint64> &posts,
                                                                     QString *error)
{
    QStringList ids;
    for (const qint64 id : posts)
        ids << QString::number(id);
    const auto rows = _strings(QStringLiteral("SELECT id || ':' || status FROM posts WHERE id IN "
                                              "(%1)")
                                   .arg(ids.join(QLatin1Char(','))),
                               {},
                               error);
    if (!rows)
        return std::nullopt;
    QHash<qint64, QString> statuses;
    for (const QString &row : *rows)
        statuses.insert(row.section(QLatin1Char(':'), 0, 0).toLongLong(),
                        row.section(QLatin1Char(':'), 1));
    return statuses;
}

//! Every queue of the history. One may be changed only when all its posts are
//! nobody's or of owners proven gone (@p gone, their locks held by the caller):
//! an owner nobody probed, come since, is not one of them.
bool PostHistoryStore::_readLeftQueues(QSqlDatabase &db,
                                       const QStringList &gone,
                                       const QStringList &alive,
                                       QMap<QString, LeftQueue> *queues,
                                       QString *error)
{
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral(
                    "SELECT q.queue_id, q.restore_state, q.post_id, p.owner_id, %1, "
                    "COALESCE(r.result_recorded, 0), COALESCE(r.finalization_state, "
                    "'none'), q.enqueued_at FROM post_queue q JOIN posts p ON p.id=q.post_id LEFT "
                    "JOIN post_runs r ON r.run_id=q.run_id ORDER BY q.queue_id, "
                    "q.restore_state DESC, q.position, q.post_id")
                    .arg(foreignPostSql(QStringLiteral("p"))))) {
        _setQueryError(error, q);
        return false;
    }
    while (q.next()) {
        LeftQueue &queue = (*queues)[q.value(0).toString()];
        queue.entries << LeftEntry{ q.value(2).toLongLong(),
                                    q.value(1).toString() == QLatin1String("deferred"),
                                    q.value(5).toInt() == 1,
                                    q.value(6).toString(),
                                    q.value(7).toString() };
        const QString owner = q.value(3).toString();
        if (q.value(4).toBool())
            queue.kept = Report::Reason::Newer;
        else if (q.value(3).isNull() || gone.contains(owner) || queue.kept == Report::Reason::Newer)
            continue;
        else if (alive.contains(owner))
            queue.kept = Report::Reason::Alive;
        else if (!queue.kept)
            queue.kept = Report::Reason::Unknown;
    }
    if (!q.lastError().isValid())
        return true;
    _setQueryError(error, q);
    return false;
}

//! The whole of queue @p queueId becomes this session's, where it is: the
//! posts leaving it too, until what is left of them is settled.
bool PostHistoryStore::_takeLeftQueue(QSqlDatabase &db,
                                      const QString &queueId,
                                      const LeftQueue &queue,
                                      QString *error)
{
    int rows = 0;
    if (!run(db,
             QStringLiteral("UPDATE posts SET owner_id=? WHERE id IN (SELECT post_id FROM "
                            "post_queue WHERE queue_id=?)"),
             { _ownerId, queueId },
             error,
             &rows))
        return false;
    if (rows == queue.entries.size())
        return true;
    if (error)
        *error = QStringLiteral("claim_conflict: queue %1").arg(queueId);
    return false;
}

bool PostHistoryStore::_moveLeftEntry(QSqlDatabase &db,
                                      const QueueEdit &edit,
                                      const QString &queueId,
                                      const LeftQueue &queue,
                                      Report *report,
                                      QString *error)
{
    const qint64 id = edit.ids.first();
    const auto entry = std::find_if(queue.entries.cbegin(),
                                    queue.entries.cend(),
                                    [id](const LeftEntry &e) { return e.postId == id; });
    const bool deferred = entry->deferred;
    QList<qint64> order;
    for (const LeftEntry &e : queue.entries)
        if (e.deferred == deferred)
            order << e.postId;
    report->post = id;
    report->listSize = static_cast<int>(order.size());
    if (edit.position < 1 || edit.position > report->listSize) {
        report->refusal = Report::Refusal::NoSuchPlace;
        return false;
    }
    report->from = static_cast<int>(order.indexOf(id)) + 1;
    if (report->from == edit.position)
        return true; // there already: nothing taken, nothing written
    order.move(report->from - 1, edit.position - 1);
    return _takeLeftQueue(db, queueId, queue, error)
        && _renumberLeftList(db, queueId, deferred, order, error);
}

//! List (@p queueId, @p deferred) holds @p order, from its first place on; its
//! revision moves on. One left empty goes.
bool PostHistoryStore::_renumberLeftList(QSqlDatabase &db,
                                         const QString &queueId,
                                         bool deferred,
                                         const QList<qint64> &order,
                                         QString *error)
{
    const QString list = deferred ? QStringLiteral("deferred") : QStringLiteral("session");
    if (order.isEmpty())
        return run(db,
                   QStringLiteral("DELETE FROM post_queue_orders WHERE queue_id=? AND "
                                  "restore_state=?"),
                   { queueId, list },
                   error);
    for (int i = 0; i < order.size(); ++i)
        if (!run(db,
                 QStringLiteral("UPDATE post_queue SET position=? WHERE post_id=?"),
                 { i, order.at(i) },
                 error))
            return false;
    return run(db,
               QStringLiteral("UPDATE post_queue_orders SET order_revision=order_revision+1 WHERE "
                              "queue_id=? AND restore_state=?"),
               { queueId, list },
               error);
}

bool PostHistoryStore::_dropLeftEntries(QSqlDatabase &db,
                                        const QueueEdit &edit,
                                        const QString &queueId,
                                        const LeftQueue &queue,
                                        Report *report,
                                        QString *error)
{
    QList<LeftEntry> leaving;
    QList<qint64> staying[2]; // session, deferred
    bool touched[2] = { false, false };
    for (const LeftEntry &entry : queue.entries) {
        if (edit.all || edit.ids.contains(entry.postId)) {
            leaving << entry;
            touched[entry.deferred ? 1 : 0] = true;
        } else {
            staying[entry.deferred ? 1 : 0] << entry.postId;
        }
    }
    if (leaving.isEmpty())
        return true;
    if (!_takeLeftQueue(db, queueId, queue, error))
        return false;
    for (const LeftEntry &entry : std::as_const(leaving))
        if (!_dropLeftEntry(db, entry, report, error))
            return false;
    for (const bool deferred : { false, true })
        if (touched[deferred ? 1 : 0]
            && !_renumberLeftList(db, queueId, deferred, staying[deferred ? 1 : 0], error))
            return false;
    return true;
}

//! One post out of its queue, its archives and its transfer kept as they are.
bool PostHistoryStore::_dropLeftEntry(QSqlDatabase &db,
                                      const LeftEntry &entry,
                                      Report *report,
                                      QString *error)
{
    const bool over = entry.finalization == QLatin1String("complete")
        || entry.finalization == QLatin1String("abandoned");
    if (over) {
        // Its run ended whole: kept as it is.
    } else if (entry.resultRecorded) {
        // Its result stands; only its last steps are given up.
        if (!run(db,
                 QStringLiteral("UPDATE post_runs SET finalization_state='abandoned', "
                                "state='terminal', finished_at=COALESCE(finished_at, ?) WHERE "
                                "run_id=(SELECT run_id FROM post_queue WHERE post_id=?)"),
                 { _now(), entry.postId },
                 error))
            return false;
        report->withoutNzb << entry.postId;
    } else if (!run(db,
                    QStringLiteral("UPDATE post_runs SET state='terminal', result='interrupted', "
                                   "result_recorded=1, end_cause='abandon', finished_at=? WHERE "
                                   "run_id=(SELECT run_id FROM post_queue WHERE post_id=?) AND "
                                   "state IN ('posting','settling')"),
                    { _now(), entry.postId },
                    error)
               || !_closeRetiredRun(db, entry.postId, error)) {
        return false;
    }
    if (!_retireRestoredEntry(db, entry.postId, error))
        return false;
    // Its sources aside, or files of it to clean: this session keeps it, its
    // places too, for the next start to settle as it does any gone owner's.
    const auto recovering = holds(db,
                                  QStringLiteral("SELECT 1 FROM posts WHERE id=? AND ")
                                      + needsRecovery(),
                                  entry.postId,
                                  error);
    const auto resumable = holds(db,
                                 QStringLiteral("SELECT 1 FROM posts p WHERE p.id=? AND ")
                                     + resumableSql(),
                                 entry.postId,
                                 error);
    if (!recovering || !resumable)
        return false;
    report->removed << entry.postId;
    if (*resumable)
        report->resumable << entry.postId;
    if (*recovering) {
        report->recovering << entry.postId;
        return true;
    }
    return run(db,
               QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=?"),
               { entry.postId },
               error)
        && _releaseDestination(db, entry.postId, error);
}
