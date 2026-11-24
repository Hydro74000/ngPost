// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What a post reserves (plan_queue.md lot C5.9): its NZB, the files next to
// it, the resources it reads or deletes. A reservation proves nothing about
// a file already there: it only keeps two posts of this history from taking
// the same place.
//
//========================================================================

#include "history/PostHistorySql.h"
#include "history/PostHistoryStore.h"
#include "queue/QueueEntry.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathKey.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QThread>

#include <algorithm>

namespace
{

constexpr int kContentionAttempts = 4;
constexpr int kDestinationSuffixes = 1000;

void fail(QString *error, const QString &text)
{
    if (error)
        *error = text;
}

//! A failed statement: its text in @p error, whether it met another
//! connection's lock in @p contention (told by SQLite's code, never by text).
bool failed(const QSqlQuery &q, QString *error, bool *contention)
{
    fail(error, q.lastError().text());
    if (contention)
        *contention = historysql::isContention(q.lastError());
    return false;
}

bool exec(QSqlDatabase &db,
          const QString &sql,
          const QVariantList &values,
          QString *error,
          bool *contention)
{
    QSqlQuery q(db);
    q.prepare(sql);
    for (const QVariant &value : values)
        q.addBindValue(value);
    return q.exec() || failed(q, error, contention);
}

struct LiveRef
{
    qint64 rowId = 0;
    qint64 postId = 0;
    PostHistoryStore::PathRef ref;
};

bool readLive(QSqlDatabase &db, QList<LiveRef> *live, QString *error, bool *contention)
{
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT id, post_id, role, path_key, scope, access, "
                               "native_identity_json FROM post_path_refs WHERE released_at IS "
                               "NULL")))
        return failed(q, error, contention);
    while (q.next()) {
        LiveRef r;
        r.rowId = q.value(0).toLongLong();
        r.postId = q.value(1).toLongLong();
        r.ref.role = q.value(2).toString();
        r.ref.key = q.value(3).toString();
        r.ref.scope = q.value(4).toString();
        r.ref.access = q.value(5).toString();
        r.ref.identityJson = q.value(6).toString();
        *live << r;
    }
    return !q.lastError().isValid() || failed(q, error, contention);
}

//! Whether two recorded identities are one file (size and time may differ).
bool sameFile(const QString &a, const QString &b)
{
    const auto ia = NativeFileIdentity::fromJson(a);
    const auto ib = NativeFileIdentity::fromJson(b);
    return ia && ib && ia->sameFile(*ib);
}

//! @p refs with the same reference given twice made one, keeping the identity
//! one of them carries; two files for one reference are refused.
bool merged(const QList<PostHistoryStore::PathRef> &refs,
            QList<PostHistoryStore::PathRef> *wanted,
            QString *error)
{
    for (const PostHistoryStore::PathRef &ref : refs) {
        if (ref.key.isEmpty() || ref.role.isEmpty() || ref.scope.isEmpty()
            || ref.access.isEmpty()) {
            fail(error, QStringLiteral("path_ref_incomplete"));
            return false;
        }
        const auto it = std::find(wanted->begin(), wanted->end(), ref);
        if (it == wanted->end()) {
            *wanted << ref;
            continue;
        }
        if (ref.identityJson.isEmpty() || ref.identityJson == it->identityJson)
            continue;
        if (!it->identityJson.isEmpty() && !sameFile(it->identityJson, ref.identityJson)) {
            fail(error, QStringLiteral("path_identity_changed: %1").arg(ref.key));
            return false;
        }
        it->identityJson = ref.identityJson;
    }
    return true;
}

//! @p again, a reference @p recorded already: nothing to do, but for an
//! identity given where none was recorded. Another file at that place is
//! refused: a reservation is not moved to whatever appeared there.
bool replay(QSqlDatabase &db,
            const LiveRef &recorded,
            const PostHistoryStore::PathRef &again,
            QString *error,
            bool *contention)
{
    if (again.identityJson.isEmpty() || again.identityJson == recorded.ref.identityJson)
        return true;
    if (!recorded.ref.identityJson.isEmpty()
        && !sameFile(recorded.ref.identityJson, again.identityJson)) {
        fail(error, QStringLiteral("path_identity_changed: %1").arg(again.key));
        return false;
    }
    return exec(db,
                QStringLiteral("UPDATE post_path_refs SET native_identity_json=? WHERE id=?"),
                { again.identityJson, recorded.rowId },
                error,
                contention);
}

//! @p path made absolute without being cleaned: a ".." after a link stays for
//! the system to follow, as the key of the path does (PathKey). Restored from
//! another current folder, it still names the place reserved.
QString absoluteAsWritten(const QString &path)
{
    const QString written = QDir::fromNativeSeparators(path);
    return QDir::isRelativePath(written) ? QDir::currentPath() + QLatin1Char('/') + written
                                         : written;
}

//! <folder>/<name>_<n>.nzb for <folder>/<name>.<ext>, built from the text of
//! @p path: nothing in it is read as a pattern.
QString suffixed(const QString &path, int n)
{
    const qsizetype slash = path.lastIndexOf(QLatin1Char('/'));
    return path.left(slash + 1) + QFileInfo(path.mid(slash + 1)).completeBaseName()
        + QLatin1Char('_') + QString::number(n) + QStringLiteral(".nzb");
}

//! In tests, a COMMIT a reader keeps waiting outside WAL mode: the next n of
//! them with NGPOST_TEST_PATH_COMMIT_BUSY=n.
bool commitHeldForTest()
{
#ifdef NGPOST_TESTING
    const int busy = qEnvironmentVariableIntValue("NGPOST_TEST_PATH_COMMIT_BUSY");
    if (busy > 0) {
        qputenv("NGPOST_TEST_PATH_COMMIT_BUSY", QByteArray::number(busy - 1));
        return true;
    }
#endif
    return false;
}

//! One try of @p work between BEGIN IMMEDIATE and COMMIT, rolled back on any
//! failure; @p contention says whether that failure was another connection's lock.
bool immediateOnce(QSqlDatabase &db,
                   const std::function<bool(QSqlDatabase &, QString *, bool *)> &work,
                   QString *error,
                   bool *contention)
{
    *contention = false;
    QSqlQuery begin(db);
    if (!begin.exec(QStringLiteral("BEGIN IMMEDIATE")))
        return failed(begin, error, contention);
    bool done = work(db, error, contention);
    if (done && commitHeldForTest()) {
        fail(error, QStringLiteral("database is locked (test)"));
        *contention = true;
        done = false;
    }
    if (done) {
        QSqlQuery commit(db);
        done = commit.exec(QStringLiteral("COMMIT")) || failed(commit, error, contention);
    }
    if (!done)
        QSqlQuery(db).exec(QStringLiteral("ROLLBACK"));
    return done;
}

} // namespace

bool PostHistoryStore::pathRefsConflict(const PathRef &a, const PathRef &b)
{
    // The same place by its key, by the folder holding it, or by what exists there.
    bool overlap = a.key == b.key
        || (a.scope == QLatin1String("tree") && pathkey::covers(a.key, b.key))
        || (b.scope == QLatin1String("tree") && pathkey::covers(b.key, a.key));
    if (!overlap && !a.identityJson.isEmpty() && !b.identityJson.isEmpty()) {
        const auto ia = NativeFileIdentity::fromJson(a.identityJson);
        const auto ib = NativeFileIdentity::fromJson(b.identityJson);
        overlap = ia && ib && ia->sameFile(*ib);
    }
    return overlap && (a.access != QLatin1String("read") || b.access != QLatin1String("read"));
}

bool PostHistoryStore::_immediateWrite(
    const std::function<bool(QSqlDatabase &, QString *, bool *)> &work,
    QString *error)
{
    if (_ownerId.isEmpty()) {
        fail(error, QStringLiteral("not_owner: no session"));
        return false;
    }
    return _immediateTransaction(work, error);
}

bool PostHistoryStore::_immediateTransaction(
    const std::function<bool(QSqlDatabase &, QString *, bool *)> &work,
    QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    if (!db.isOpen())
        return false;
    // Read and write in one transaction no other process can interleave. A
    // database held elsewhere beyond busy_timeout (at BEGIN, during the work
    // or at COMMIT) has the whole of it tried again; any other failure ends it.
    QString err;
    for (int attempt = 0; attempt < kContentionAttempts; ++attempt) {
        if (attempt > 0)
            QThread::msleep(50UL * static_cast<unsigned long>(attempt));
        err.clear();
        bool contention = false;
        if (immediateOnce(db, work, &err, &contention))
            return true;
        if (!contention) {
            fail(error, err);
            return false;
        }
    }
    fail(error, QStringLiteral("database_busy: %1").arg(err));
    return false;
}

bool PostHistoryStore::reservePaths(qint64 postId,
                                    const QString &runId,
                                    const QList<PathRef> &refs,
                                    QString *error)
{
    return _immediateWrite([&](QSqlDatabase &db, QString *err, bool *contention) {
        return _reservePathsIn(db, postId, runId, refs, err, contention);
    }, error);
}

bool PostHistoryStore::_reservePathsIn(QSqlDatabase &db,
                                       qint64 postId,
                                       const QString &runId,
                                       const QList<PathRef> &refs,
                                       QString *error,
                                       bool *contention)
{
    QList<PathRef> wanted;
    if (!merged(refs, &wanted, error) || !_checkQueuedRun(db, postId, runId, error))
        return false;
    QList<LiveRef> live;
    if (!readLive(db, &live, error, contention))
        return false;
    QList<PathRef> added;
    for (const PathRef &ref : std::as_const(wanted)) {
        const LiveRef *same = nullptr;
        for (const LiveRef &other : std::as_const(live)) {
            if (other.postId == postId && other.ref == ref) {
                same = &other; // the same one again
                continue;
            }
            if (pathRefsConflict(ref, other.ref)) {
                fail(error,
                     QStringLiteral("path_reserved: %1 (%2 of post %3)")
                         .arg(ref.key, other.ref.role)
                         .arg(other.postId));
                return false;
            }
        }
        for (const PathRef &mine : std::as_const(added))
            if (pathRefsConflict(ref, mine)) {
                fail(error, QStringLiteral("path_reserved: %1 (twice)").arg(ref.key));
                return false;
            }
        added << ref;
        if (same) {
            if (!replay(db, *same, ref, error, contention))
                return false;
            continue;
        }
        if (!exec(db,
                  QStringLiteral(
                      "INSERT INTO post_path_refs(post_id, run_id, role, path_key, "
                      "scope, access, native_identity_json) VALUES(?, ?, ?, ?, ?, ?, ?)"),
                  { postId,
                    runId,
                    ref.role,
                    ref.key,
                    ref.scope,
                    ref.access,
                    ref.identityJson.isEmpty() ? historysql::nullString()
                                               : QVariant(ref.identityJson) },
                  error,
                  contention))
            return false;
    }
    return true;
}

bool PostHistoryStore::_destinationRefs(const PostingJobOptions &job,
                                        QList<PathRef> *refs,
                                        QString *error)
{
    refs->clear();
    if (job.nzbFilePath.isEmpty())
        return true;
    QStringList paths{ job.nzbFilePath };
    if (job.copyNfoWithNzb)
        paths << adjacentNfoPath(job.nzbFilePath);
    for (const QString &path : std::as_const(paths)) {
        const auto key = pathkey::of(path, error, pathkey::Last::Entry);
        if (!key)
            return false;
        PathRef ref;
        ref.role = refs->isEmpty() ? QStringLiteral("nzb") : QStringLiteral("metadata");
        ref.key = *key;
        ref.scope = QStringLiteral("exact");
        ref.access = QStringLiteral("write");
        *refs << ref;
    }
    return true;
}

bool PostHistoryStore::_chooseDestination(QSqlDatabase &db,
                                          PostingJobOptions &job,
                                          QList<PathRef> *refs,
                                          QString *error)
{
    if (job.nzbFilePath.isEmpty())
        return _destinationRefs(job, refs, error);
    QList<LiveRef> live;
    if (!readLive(db, &live, error, nullptr))
        return false;
    const QString asked = absoluteAsWritten(job.nzbFilePath);
    PostingJobOptions candidate;
    candidate.copyNfoWithNzb = job.copyNfoWithNzb;
    for (int n = 0; n <= kDestinationSuffixes; ++n) {
        candidate.nzbFilePath = n == 0 ? asked : suffixed(asked, n);
        const QString nfo = adjacentNfoPath(candidate.nzbFilePath);
        const auto there = NativeFileIdentity::probe(candidate.nzbFilePath);
        const auto nfoThere = job.copyNfoWithNzb ? NativeFileIdentity::probe(nfo)
                                                 : NativeFileIdentity::Presence::Absent;
        // Neither present nor absent: nothing can be said of any name there.
        if (there == NativeFileIdentity::Presence::Unknown
            || nfoThere == NativeFileIdentity::Presence::Unknown) {
            fail(error, QStringLiteral("path_unresolved: %1").arg(candidate.nzbFilePath));
            return false;
        }
        const bool occupied = there == NativeFileIdentity::Presence::Present
            || nfoThere == NativeFileIdentity::Presence::Present;
        if (occupied && !job.overwriteNzb)
            continue;
        QString keyError;
        if (!_destinationRefs(candidate, refs, &keyError)) {
            if (occupied)
                continue;          // a name there that cannot be followed (a dangling link)
            fail(error, keyError); // an ancestor that cannot be told: no place at all
            return false;
        }
        const bool taken = std::any_of(refs->cbegin(), refs->cend(), [&live](const PathRef &ref) {
            return std::any_of(live.cbegin(), live.cend(), [&ref](const LiveRef &other) {
                return pathRefsConflict(ref, other.ref);
            });
        });
        if (!taken) {
            job.nzbFilePath = candidate.nzbFilePath;
            return true;
        }
    }
    fail(error, QStringLiteral("nzb_destination_exhausted: %1").arg(job.nzbFilePath));
    return false;
}

bool PostHistoryStore::_settleDestination(QSqlDatabase &db,
                                          queue::QueueEntry &entry,
                                          QList<PathRef> *refs,
                                          bool *chosen,
                                          QString *error)
{
    *chosen = false;
    refs->clear();
    QSqlQuery post(db);
    post.prepare(QStringLiteral("SELECT status, nzb_path FROM posts WHERE id=?"));
    post.addBindValue(entry.postId);
    if (!post.exec())
        return failed(post, error, nullptr);
    // Once transferred, a post keeps the destination it was given.
    if (!post.next() || post.value(0).toString() != QLatin1String("queued"))
        return true;
    QSqlQuery held(db);
    held.prepare(QStringLiteral("SELECT DISTINCT role FROM post_path_refs WHERE post_id=? AND "
                                "released_at IS NULL AND role IN ('nzb','metadata')"));
    held.addBindValue(entry.postId);
    if (!held.exec())
        return failed(held, error, nullptr);
    QSet<QString> roles;
    while (held.next())
        roles.insert(held.value(0).toString());
    const PostingJobOptions &job = entry.options.job;
    QSet<QString> wanted;
    if (!job.nzbFilePath.isEmpty())
        wanted.insert(QStringLiteral("nzb"));
    if (!job.nzbFilePath.isEmpty() && job.copyNfoWithNzb)
        wanted.insert(QStringLiteral("metadata"));
    if (post.value(1).toString() == job.nzbFilePath && roles == wanted)
        return true;
    if (!exec(db,
              QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? AND "
                             "released_at IS NULL AND role IN ('nzb','metadata')"),
              { _now(), entry.postId },
              error,
              nullptr)
        || !_chooseDestination(db, entry.options.job, refs, error))
        return false;
    entry.name = QFileInfo(entry.options.job.nzbFilePath).completeBaseName();
    *chosen = true;
    return true;
}

bool PostHistoryStore::_releaseDestination(QSqlDatabase &db, qint64 postId, QString *error)
{
    return exec(db,
                QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? AND "
                               "released_at IS NULL AND role IN ('nzb','metadata','postinfo') AND "
                               "NOT EXISTS (SELECT 1 FROM post_queue WHERE post_id=?) AND EXISTS "
                               "(SELECT 1 FROM posts WHERE id=? AND owner_id IS NULL)"),
                { _now(), postId, postId, postId },
                error,
                nullptr);
}

bool PostHistoryStore::releasePaths(qint64 postId, QString *error)
{
    return _immediateWrite([&](QSqlDatabase &db, QString *err, bool *contention) {
        // Only the session that owns the post lets go of what it reserved.
        QSqlQuery owner(db);
        owner.prepare(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"));
        owner.addBindValue(postId);
        if (!owner.exec())
            return failed(owner, err, contention);
        if (!owner.next() || owner.value(0).toString() != _ownerId) {
            fail(err, QStringLiteral("not_owner: post %1").arg(postId));
            return false;
        }
        return exec(db,
                    QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? "
                                   "AND released_at IS NULL"),
                    { _now(), postId },
                    err,
                    contention);
    }, error);
}

QList<PostHistoryStore::PathRef> PostHistoryStore::livePathRefs(qint64 postId, QString *error)
{
    QList<PathRef> refs;
    if (!initialize(error))
        return refs;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT role, path_key, scope, access, native_identity_json FROM "
                             "post_path_refs WHERE post_id=? AND released_at IS NULL ORDER BY id"));
    q.addBindValue(postId);
    if (!q.exec()) {
        fail(error, q.lastError().text());
        return refs;
    }
    while (q.next()) {
        PathRef ref;
        ref.role = q.value(0).toString();
        ref.key = q.value(1).toString();
        ref.scope = q.value(2).toString();
        ref.access = q.value(3).toString();
        ref.identityJson = q.value(4).toString();
        refs << ref;
    }
    return refs;
}

bool PostHistoryStore::stageNzbPublication(qint64 postId,
                                           const QString &path,
                                           const QString &identityJson,
                                           QString *error)
{
    QString err;
    const auto recorded = nzbPublication(postId, &err);
    if (!err.isEmpty()) {
        fail(error, err);
        return false;
    }
    NzbPublication next;
    next.path = path;
    next.identityJson = recorded && recorded->path == path ? recorded->identityJson : QString();
    next.pendingJson = identityJson;
    return _writeNzbPublication(postId, next, error);
}

bool PostHistoryStore::confirmNzbPublication(qint64 postId,
                                             const QString &path,
                                             const QString &identityJson,
                                             QString *error)
{
    NzbPublication next;
    next.path = path;
    next.identityJson = identityJson;
    return _writeNzbPublication(postId, next, error);
}

bool PostHistoryStore::_writeNzbPublication(qint64 postId,
                                            const NzbPublication &publication,
                                            QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    if (!db.isOpen())
        return false;
    const QString json = QString::fromUtf8(
        QJsonDocument(QJsonObject{ { QStringLiteral("path"), publication.path },
                                   { QStringLiteral("identity"), publication.identityJson },
                                   { QStringLiteral("pending"), publication.pendingJson } })
            .toJson(QJsonDocument::Compact));
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE post_info SET nzb_publication_json=? WHERE post_id=?"));
    q.addBindValue(json);
    q.addBindValue(postId);
    if (!q.exec())
        return failed(q, error, nullptr);
    if (q.numRowsAffected() == 1)
        return true;
    // A post without its info row yet.
    return exec(db,
                QStringLiteral("INSERT INTO post_info(post_id, nzb_publication_json) VALUES(?, ?)"),
                { postId, json },
                error,
                nullptr);
}

std::optional<PostHistoryStore::NzbPublication> PostHistoryStore::nzbPublication(qint64 postId,
                                                                                 QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    if (!db.isOpen())
        return std::nullopt;
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT nzb_publication_json FROM post_info WHERE post_id=?"));
    q.addBindValue(postId);
    if (!q.exec()) {
        failed(q, error, nullptr);
        return std::nullopt;
    }
    if (!q.next() || q.value(0).isNull())
        return std::nullopt;
    const QJsonObject o = QJsonDocument::fromJson(q.value(0).toString().toUtf8()).object();
    NzbPublication publication;
    publication.path = o.value(QStringLiteral("path")).toString();
    publication.identityJson = o.value(QStringLiteral("identity")).toString();
    publication.pendingJson = o.value(QStringLiteral("pending")).toString();
    return publication;
}
