// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
// Histories as released versions left them, for the tests of their upgrade.
#ifndef TESTS_COMMON_OLDHISTORY_H
#define TESTS_COMMON_OLDHISTORY_H

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QString>
#include <QUuid>
#include <QVariant>

namespace oldhistory
{

//! The tables ngPost 5.7 (schema v5) and 5.5 (schema v3) made, taken from
//! their sources: never to be brought up to date.
inline constexpr const char *kStatements[] = {
    "CREATE TABLE IF NOT EXISTS schema_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL)",
    "CREATE TABLE IF NOT EXISTS posts (id INTEGER PRIMARY KEY AUTOINCREMENT,created_at TEXT NOT "
    "NULL,started_at TEXT,finished_at TEXT,nzb_name TEXT NOT NULL,nzb_path TEXT,status TEXT NOT "
    "NULL,size_bytes INTEGER DEFAULT 0,avg_speed TEXT,nb_files INTEGER DEFAULT 0,nb_articles "
    "INTEGER DEFAULT 0,nb_failed_articles INTEGER DEFAULT 0,rar_name TEXT,rar_pass "
    "TEXT,has_password INTEGER DEFAULT 0,password_stored INTEGER DEFAULT 0,password_origin "
    "TEXT,from_addr TEXT,do_compress INTEGER DEFAULT 0,do_par2 INTEGER DEFAULT "
    "0,obfuscate_articles INTEGER DEFAULT 0,obfuscate_file_name INTEGER DEFAULT 0,resume_state "
    "TEXT,resume_reason TEXT)",
    "CREATE TABLE IF NOT EXISTS post_groups (post_id INTEGER NOT NULL,group_name TEXT NOT "
    "NULL,FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE CASCADE)",
    "CREATE TABLE IF NOT EXISTS post_files (id INTEGER PRIMARY KEY AUTOINCREMENT,post_id INTEGER "
    "NOT NULL,ordinal INTEGER NOT NULL,original_path TEXT,posted_name TEXT,size_bytes INTEGER "
    "DEFAULT 0,mtime_epoch INTEGER DEFAULT 0,total_articles INTEGER DEFAULT 0,groups_text "
    "TEXT,status TEXT NOT NULL,FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE "
    "CASCADE,UNIQUE(post_id, ordinal))",
    "CREATE TABLE IF NOT EXISTS post_article_attempts (id INTEGER PRIMARY KEY "
    "AUTOINCREMENT,file_id INTEGER NOT NULL,part INTEGER NOT NULL,attempt_no INTEGER NOT "
    "NULL,msg_id TEXT,status TEXT NOT NULL,error TEXT,created_at TEXT NOT NULL,finished_at "
    "TEXT,FOREIGN KEY(file_id) REFERENCES post_files(id) ON DELETE CASCADE)",
    "CREATE INDEX IF NOT EXISTS idx_posts_status ON posts(status)",
    "CREATE INDEX IF NOT EXISTS idx_articles_status ON post_articles(status)",
    "CREATE INDEX IF NOT EXISTS idx_groups_post ON post_groups(post_id)",
    "CREATE INDEX IF NOT EXISTS idx_files_post ON post_files(post_id)",
    "CREATE INDEX IF NOT EXISTS idx_attempts_file_part ON post_article_attempts(file_id, part)",
    "CREATE TABLE IF NOT EXISTS post_info (post_id INTEGER PRIMARY KEY,par2_pct "
    "INTEGER,post_size_bytes INTEGER,active_seconds INTEGER,article_size_bytes "
    "INTEGER,source_path TEXT,original_name TEXT,app_version TEXT,FOREIGN KEY(post_id) REFERENCES "
    "posts(id) ON DELETE CASCADE)",
    "CREATE TABLE IF NOT EXISTS post_meta (post_id INTEGER NOT NULL,key TEXT NOT NULL,value "
    "TEXT,scope TEXT NOT NULL DEFAULT 'local' CHECK(scope IN ('local','nzb')),PRIMARY "
    "KEY(post_id, key),FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE CASCADE)",
};
inline constexpr char kArticlesV5[] =
    "CREATE TABLE IF NOT EXISTS post_articles (file_id INTEGER NOT NULL,part INTEGER NOT NULL,pos "
    "INTEGER DEFAULT 0,bytes INTEGER DEFAULT 0,body_bytes INTEGER DEFAULT 0,status TEXT NOT "
    "NULL,msg_id TEXT,error TEXT,updated_at TEXT,FOREIGN KEY(file_id) REFERENCES post_files(id) "
    "ON DELETE CASCADE,PRIMARY KEY(file_id, part)) WITHOUT ROWID";
inline constexpr char kArticlesV3[] =
    "CREATE TABLE IF NOT EXISTS post_articles (file_id INTEGER NOT NULL,part INTEGER NOT NULL,pos "
    "INTEGER DEFAULT 0,bytes INTEGER DEFAULT 0,status TEXT NOT NULL,msg_id TEXT,error "
    "TEXT,updated_at TEXT,FOREIGN KEY(file_id) REFERENCES post_files(id) ON DELETE "
    "CASCADE,PRIMARY KEY(file_id, part))";

//! Writes at @p path the history of schema @p schema (5, or 3) with @p posts
//! posts "post-1"... of two articles each, their passwords kept, and
//! @p orphans articles of no file. In WAL mode, as ngPost leaves it.
inline bool write(const QString &path, int schema, int posts, int orphans = 0)
{
    const QString name = QUuid::createUuid().toString();
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(path);
        ok = db.open();
        QSqlQuery q(db);
        const auto run = [&q, &ok](const QString &sql, const QVariantList &values = {}) {
            ok = ok && q.prepare(sql);
            for (const QVariant &value : values)
                q.addBindValue(value);
            ok = ok && q.exec();
            q.finish();
        };
        run(QStringLiteral("PRAGMA journal_mode=WAL"));
        ok = ok && db.transaction();
        for (const char *sql : kStatements) {
            // The index on the articles comes after their table.
            if (QLatin1String(sql).contains(QLatin1String("idx_articles_status")))
                run(QLatin1String(schema < 5 ? kArticlesV3 : kArticlesV5));
            run(QLatin1String(sql));
        }
        run(QStringLiteral("INSERT INTO schema_meta VALUES('version', ?)"),
            { QString::number(schema) });
        for (int id = 1; id <= posts; ++id) {
            run(QStringLiteral("INSERT INTO posts(id, created_at, nzb_name, status, rar_pass, "
                               "has_password, password_stored, nb_files, nb_articles) "
                               "VALUES(?, '2026-01-01T00:00:00', ?, 'done', ?, 1, 1, 1, 2)"),
                { id, QStringLiteral("post-%1").arg(id), QStringLiteral("secret-%1").arg(id) });
            run(QStringLiteral("INSERT INTO post_files(id, post_id, ordinal, posted_name, "
                               "size_bytes, total_articles, status) "
                               "VALUES(?, ?, 1, 'a.rar', 1000, 2, 'done')"),
                { id, id });
            for (int part = 1; part <= 2; ++part)
                run(QStringLiteral("INSERT INTO post_articles(file_id, part, bytes, status, "
                                   "msg_id) VALUES(?, ?, 500, 'posted', ?)"),
                    { id, part, QStringLiteral("m%1.%2@x").arg(id).arg(part) });
        }
        // Rows its foreign keys refuse: from a time when they were not on.
        for (int part = 1; part <= orphans; ++part)
            run(QStringLiteral("INSERT INTO post_articles(file_id, part, status) "
                               "VALUES(999999, ?, 'posted')"),
                { part });
        ok = ok && db.commit();
        q = QSqlQuery();
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return ok;
}

//! The first value of @p sql on the database at @p path.
inline QVariant value(const QString &path, const QString &sql)
{
    const QString name = QUuid::createUuid().toString();
    QVariant found;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(path);
        if (db.open()) {
            QSqlQuery q(db);
            if (q.exec(sql) && q.next())
                found = q.value(0);
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return found;
}

} // namespace oldhistory

#endif // TESTS_COMMON_OLDHISTORY_H
