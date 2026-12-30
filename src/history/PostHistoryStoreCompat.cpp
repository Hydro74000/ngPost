// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Forward compatibility of the posting history: what lets this version keep
// working on a history a newer ngPost wrote, as long as that one follows the
// rules of docs/history-schema-evolution.md.
//
// - schema_meta 'compat': the oldest schema still allowed to write the
//   history. Absent, it is the version itself: a newer ngPost has to say so
//   for an older one to write its history at all.
// - A newer history this version may write is checked, never changed: no
//   table, column, index or version of it is created or rewritten here.
// - posts.min_schema: set by a newer ngPost on a post that depends on what an
//   older one does not know. Such a post, and every post of a queue holding
//   one, is left to it: shown, never resumed, recovered, claimed, swept,
//   deleted or regenerated here, and every connection refuses to change them.
//
//========================================================================

#include "history/PostHistorySql.h"
#include "history/PostHistoryStore.h"

#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

using historysql::run;

namespace
{

void setError(QString *error, const QSqlQuery &q)
{
    if (error)
        *error = q.lastError().text();
}

//! A positive integer as schema_meta stores it, or nullopt.
std::optional<int> schemaNumber(const QVariant &value)
{
    bool ok = false;
    const int n = value.toString().toInt(&ok);
    return ok && n > 0 ? std::optional<int>(n) : std::nullopt;
}

//! Whether the post @p postId names (an SQL expression) is left to a newer
//! ngPost: marked above this version, or queued with one that is. Led by the
//! marked posts (idx_posts_min_schema): none in a history only this version
//! wrote, so that every row change pays next to nothing for it.
QString foreignById(const QString &postId)
{
    return QStringLiteral("EXISTS (SELECT 1 FROM main.posts fm WHERE fm.min_schema > %2 AND "
                          "(fm.id=(%1) OR EXISTS (SELECT 1 FROM main.post_queue fa JOIN "
                          "main.post_queue fb ON fb.queue_id=fa.queue_id WHERE fa.post_id=fm.id "
                          "AND fb.post_id=(%1))))")
        .arg(postId)
        .arg(PostHistoryStore::kSchemaVersion);
}

//! Whether the queue @p queueId names holds a post a newer ngPost marked.
QString foreignQueue(const QString &queueId)
{
    return QStringLiteral("EXISTS (SELECT 1 FROM main.posts fm JOIN main.post_queue fa ON "
                          "fa.post_id=fm.id WHERE fm.min_schema > %2 AND fa.queue_id=(%1))")
        .arg(queueId)
        .arg(PostHistoryStore::kSchemaVersion);
}

//! A table holding rows of a post or of a queue, and how one of its rows
//! names them (%1: OLD or NEW; null when it names none).
struct Attachment
{
    const char *table;
    const char *post;
    const char *queue;
};

constexpr Attachment kAttachments[] = {
    { "post_groups", "%1.post_id", nullptr },
    { "post_files", "%1.post_id", nullptr },
    { "post_articles", "SELECT post_id FROM main.post_files WHERE id=%1.file_id", nullptr },
    { "post_article_attempts", "SELECT post_id FROM main.post_files WHERE id=%1.file_id", nullptr },
    { "post_info", "%1.post_id", nullptr },
    { "post_meta", "%1.post_id", nullptr },
    { "post_runs", "%1.post_id", nullptr },
    { "post_artifact_sets", "%1.post_id", nullptr },
    { "post_run_artifacts",
      "SELECT post_id FROM main.post_artifact_sets WHERE artifact_set_id=%1.artifact_set_id",
      nullptr },
    { "post_queue", "%1.post_id", "%1.queue_id" },
    { "post_queue_orders", nullptr, "%1.queue_id" },
    { "post_queue_intents", "%1.target_post_id", "%1.queue_id" },
    { "post_source_moves", "%1.post_id", nullptr },
    { "post_path_refs", "%1.post_id", nullptr },
    { "post_source_inventory", "%1.post_id", nullptr },
};

//! The condition on the row @p row (OLD or NEW) of @p a.
QString leftToNewer(const Attachment &a, const QString &row)
{
    QStringList conditions;
    if (a.post)
        conditions << foreignById(QLatin1String(a.post).arg(row));
    if (a.queue)
        conditions << foreignQueue(QLatin1String(a.queue).arg(row));
    return conditions.join(QStringLiteral(" OR "));
}

QString guard(const QString &table, const QString &event, const QString &when)
{
    return QStringLiteral("CREATE TEMP TRIGGER IF NOT EXISTS ngpost_guard_%1_%2 BEFORE %3 ON "
                          "main.%1 WHEN %4 BEGIN SELECT RAISE(ABORT, 'foreign_post: managed by "
                          "a newer ngPost'); END")
        .arg(table, event.toLower(), event, when);
}

//! A guard, by the table it watches.
struct Guard
{
    QString table;
    QString sql;
};

//! The guards: a post a newer ngPost marked, every post queued with it, and
//! every row of them refuse any change, a delete before any cascade. Checked
//! on the row as it was and as it would be, so that no row moves to or from
//! such a post or queue either.
QList<Guard> guardStatements()
{
    const QString above = QString::number(PostHistoryStore::kSchemaVersion);
    const QString oldMarked = QStringLiteral("COALESCE(OLD.min_schema, 0) > %1 OR %2")
                                  .arg(above, foreignById(QStringLiteral("OLD.id")));
    const QString newMarked = QStringLiteral("COALESCE(NEW.min_schema, 0) > ") + above;
    const QString posts = QStringLiteral("posts");
    QList<Guard> statements{
        { posts, guard(posts, QStringLiteral("INSERT"), newMarked) },
        { posts,
          guard(posts,
                QStringLiteral("UPDATE"),
                QStringLiteral("%1 OR %2").arg(oldMarked, newMarked)) },
        { posts, guard(posts, QStringLiteral("DELETE"), oldMarked) },
    };
    for (const Attachment &a : kAttachments) {
        const QString table = QLatin1String(a.table);
        const QString before = leftToNewer(a, QStringLiteral("OLD"));
        const QString after = leftToNewer(a, QStringLiteral("NEW"));
        statements << Guard{ table, guard(table, QStringLiteral("INSERT"), after) }
                   << Guard{ table,
                             guard(table,
                                   QStringLiteral("UPDATE"),
                                   QStringLiteral("(%1) OR (%2)").arg(before, after)) }
                   << Guard{ table, guard(table, QStringLiteral("DELETE"), before) };
    }
    return statements;
}

//! Names of the columns of @p table in @p db.
bool columnsOf(QSqlDatabase &db, const QString &table, QSet<QString> *columns, QString *error)
{
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("PRAGMA table_info(\"%1\")").arg(table))) {
        setError(error, q);
        return false;
    }
    while (q.next())
        columns->insert(q.value(1).toString());
    return true;
}

//! Every table, column and index of @p reference is in @p db.
bool holdsShape(QSqlDatabase &reference, QSqlDatabase &db, int version, QString *error)
{
    QSqlQuery objects(reference);
    if (!objects.exec(QStringLiteral("SELECT type, name FROM sqlite_master WHERE type IN "
                                     "('table','index') AND name NOT LIKE 'sqlite\\_%' ESCAPE '\\' "
                                     "ORDER BY name"))) {
        setError(error, objects);
        return false;
    }
    const auto lacks = [&](const QString &what) {
        if (error)
            *error = QStringLiteral("history_shape: this history, written by schema v%1, lacks "
                                    "%2 that this version needs; update ngPost")
                         .arg(version)
                         .arg(what);
        return false;
    };
    while (objects.next()) {
        const QString type = objects.value(0).toString();
        const QString name = objects.value(1).toString();
        QSqlQuery found(db);
        found.prepare(QStringLiteral("SELECT 1 FROM sqlite_master WHERE type=? AND name=?"));
        found.addBindValue(type);
        found.addBindValue(name);
        if (!found.exec()) {
            setError(error, found);
            return false;
        }
        if (!found.next())
            return lacks(QStringLiteral("the %1 %2").arg(type, name));
        if (type != QLatin1String("table"))
            continue;
        QSet<QString> wanted;
        QSet<QString> present;
        if (!columnsOf(reference, name, &wanted, error) || !columnsOf(db, name, &present, error))
            return false;
        for (const QString &column : std::as_const(wanted))
            if (!present.contains(column))
                return lacks(QStringLiteral("the column %1.%2").arg(name, column));
    }
    if (objects.lastError().isValid()) {
        setError(error, objects);
        return false;
    }
    return true;
}

} // namespace

bool PostHistoryStore::_readSchemaStamp(QSqlDatabase &db, SchemaStamp *stamp, QString *error)
{
    *stamp = SchemaStamp();
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral(
            "SELECT 1 FROM sqlite_master WHERE type='table' AND name='schema_meta'"))) {
        setError(error, q);
        return false;
    }
    if (!q.next())
        return true; // a new database, or one older than the version row
    q.finish();
    if (!q.exec(QStringLiteral(
            "SELECT key, value FROM schema_meta WHERE key IN ('version','compat')"))) {
        setError(error, q);
        return false;
    }
    std::optional<int> compat;
    bool hasCompat = false;
    while (q.next()) {
        const std::optional<int> n = schemaNumber(q.value(1));
        if (q.value(0).toString() == QLatin1String("version")) {
            if (!n) {
                if (error)
                    *error = QStringLiteral("invalid history schema version '%1'")
                                 .arg(q.value(1).toString());
                return false;
            }
            stamp->hasVersion = true;
            stamp->version = *n;
        } else {
            hasCompat = true;
            compat = n;
        }
    }
    if (q.lastError().isValid()) {
        setError(error, q);
        return false;
    }
    // Only a version can let older ones in, never further than itself.
    if (hasCompat && (!compat || !stamp->hasVersion || *compat > stamp->version)) {
        if (error)
            *error = QStringLiteral("invalid history schema compatibility '%1'")
                         .arg(compat ? QString::number(*compat) : QStringLiteral("?"));
        return false;
    }
    stamp->compat = hasCompat ? *compat : stamp->version;
    return true;
}

bool PostHistoryStore::_refuseFutureSchema(const SchemaStamp &stamp, QString *error)
{
    if (stamp.compat <= kSchemaVersion)
        return true;
    if (error)
        *error = QStringLiteral(
                     "this history database was written by a newer ngPost (schema v%1, this "
                     "version understands v%2); update ngPost rather than risking your history")
                     .arg(stamp.version)
                     .arg(kSchemaVersion);
    return false;
}

std::optional<bool> PostHistoryStore::_upgradeAsks(QSqlDatabase &db,
                                                   const SchemaStamp &stamp,
                                                   QString *error)
{
    if (stamp.hasVersion && stamp.version >= kOldestReader)
        return false;
    for (const QString &table : { QStringLiteral("posts"), QStringLiteral("post_articles") }) {
        QSqlQuery q(db);
        q.prepare(QStringLiteral("SELECT 1 FROM sqlite_master WHERE type='table' AND name=?"));
        q.addBindValue(table);
        if (!q.exec()) {
            setError(error, q);
            return std::nullopt;
        }
        if (!q.next())
            continue;
        q.finish();
        if (!q.exec(QStringLiteral("SELECT 1 FROM %1 LIMIT 1").arg(table))) {
            setError(error, q);
            return std::nullopt;
        }
        if (q.next())
            return true;
    }
    return false;
}

bool PostHistoryStore::_checkCurrentShape(QSqlDatabase &db, QString *error)
{
    // The reference: a history of this version, made the way a new one is.
    const QString name = QStringLiteral("ngpost_history_shape_%1")
                             .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    int version = 0;
    {
        QSqlQuery q(db);
        if (q.exec(QStringLiteral("SELECT value FROM schema_meta WHERE key='version'")) && q.next())
            version = q.value(0).toInt();
    }
    bool ok = false;
    {
        QSqlDatabase reference = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        reference.setDatabaseName(QStringLiteral(":memory:"));
        if (!reference.open()) {
            if (error)
                *error = reference.lastError().text();
        } else {
            ok = _createAndMigrate(reference, error) && holdsShape(reference, db, version, error);
        }
        reference.close();
    }
    QSqlDatabase::removeDatabase(name);
    return ok;
}

bool PostHistoryStore::hasForeignMarker(QSqlDatabase &db)
{
    QSet<QString> columns;
    return columnsOf(db, QStringLiteral("posts"), &columns, nullptr)
        && columns.contains(QStringLiteral("min_schema"));
}

bool PostHistoryStore::installForeignGuards(QSqlDatabase &db, QString *error)
{
    // Only on the tables there: a history without one is refused by its
    // shape (newer) or gets it from its migration, which installs them again.
    QSet<QString> tables;
    {
        QSqlQuery q(db);
        if (!q.exec(QStringLiteral("SELECT name FROM sqlite_master WHERE type='table'"))) {
            setError(error, q);
            return false;
        }
        while (q.next())
            tables.insert(q.value(0).toString());
    }
    static const QList<Guard> guards = guardStatements();
    for (const Guard &g : guards)
        if (tables.contains(g.table) && !run(db, g.sql, {}, error))
            return false;
    return true;
}

QString PostHistoryStore::foreignPostSql(const QString &alias)
{
    // Marked, or queued with one that is: a queue a newer ngPost left is left
    // to it whole, its order, intent and every entry. Led by the marked posts.
    return QStringLiteral(
               "(COALESCE(%1.min_schema, 0) > %2 OR EXISTS (SELECT 1 FROM posts fm JOIN "
               "post_queue fa ON fa.post_id=fm.id JOIN post_queue fb ON fb.queue_id=fa.queue_id "
               "WHERE fm.min_schema > %2 AND fb.post_id=%1.id))")
        .arg(alias)
        .arg(kSchemaVersion);
}

std::optional<bool> PostHistoryStore::isForeignPost(qint64 postId, QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT %1 FROM posts p WHERE p.id=?")
                  .arg(foreignPostSql(QStringLiteral("p"))));
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return std::nullopt;
    }
    return q.next() && q.value(0).toBool();
}

bool PostHistoryStore::refuseForeignPost(qint64 postId, QString *error)
{
    const std::optional<bool> foreign = isForeignPost(postId, error);
    if (!foreign)
        return false;
    if (*foreign) {
        if (error)
            *error = QStringLiteral("foreign_post: post %1 is managed by a newer ngPost; update "
                                    "ngPost to change it")
                         .arg(postId);
        return false;
    }
    return true;
}
