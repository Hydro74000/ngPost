// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// What a post reserves (plan_queue.md lot C5.9): its NZB, the files next to
// it, the resources it reads or deletes. A reservation proves nothing about
// a file already there: it only keeps two posts of this history from taking
// the same place.
//
//========================================================================

#include "PostingJobOptionsCodec.h"
#include "history/PostHistorySql.h"
#include "history/PostHistoryStore.h"
#include "queue/QueueEntry.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathKey.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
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
    QString *error,
    bool *busy)
{
    if (busy)
        *busy = false;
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
    if (busy)
        *busy = true;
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
                _refused = queue::CommitRefusal::Conflict;
                fail(error,
                     QStringLiteral("path_reserved: %1 (%2 of post %3)")
                         .arg(ref.key, other.ref.role)
                         .arg(other.postId));
                return false;
            }
        }
        for (const PathRef &mine : std::as_const(added))
            if (pathRefsConflict(ref, mine)) {
                _refused = queue::CommitRefusal::Conflict;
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
                      "scope, access, native_identity_json, artifact_set_id) VALUES(?, ?, ?, ?, "
                      "?, ?, ?, ?)"),
                  { postId,
                    runId,
                    ref.role,
                    ref.key,
                    ref.scope,
                    ref.access,
                    ref.identityJson.isEmpty() ? historysql::nullString()
                                               : QVariant(ref.identityJson),
                    ref.artifactSetId.isEmpty() ? historysql::nullString()
                                                : QVariant(ref.artifactSetId) },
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

QString PostHistoryStore::sourcesNeeded()
{
    // A set not discarded that posts originals (a PAR2 alone) or whose tool is
    // not proven stopped (its descendants may still read them), or a source
    // move not settled. Binds the post id twice.
    return QStringLiteral(
        "EXISTS (SELECT 1 FROM post_artifact_sets s WHERE s.post_id=? AND "
        "s.state<>'discarded' AND (s.tool_state NOT IN ('idle','stopped_verified') OR EXISTS "
        "(SELECT 1 FROM post_run_artifacts a WHERE a.artifact_set_id=s.artifact_set_id AND "
        "a.role='source'))) OR EXISTS (SELECT 1 FROM post_source_moves m WHERE m.post_id=? AND "
        "m.state IN ('planned','moved','blocked'))");
}

bool PostHistoryStore::sourcesMutated(const PersistedQueueOptions &options)
{
    return options.job.delFilesAfterPost
        || (options.job.doCompress && options.job.obfuscateFileName);
}

//! The identity of what @p path names, a link followed: the resource itself,
//! whichever of its names (hard links, links) a post was given.
static std::optional<NativeFileIdentity> resourceIdentity(const QString &path)
{
    const QString target = QFileInfo(path).canonicalFilePath();
    return target.isEmpty() ? std::nullopt : NativeFileIdentity::of(target);
}

bool PostHistoryStore::_representedBy(QSqlDatabase &db,
                                      const PersistedQueueOptions &options,
                                      qint64 *byPost,
                                      QString *error)
{
    *byPost = 0;
    QList<LiveRef> live;
    if (!readLive(db, &live, error, nullptr))
        return false;
    // What the watcher reported decides, not what comes along with it (a
    // .nfo several posts bundle).
    for (const PersistedSource &source : options.sources) {
        if (!options.job.inputPaths.isEmpty() && !options.job.inputPaths.contains(source.path))
            continue;
        const auto key = pathkey::of(source.path, error);
        if (!key)
            return false;
        const auto identity = resourceIdentity(source.path);
        for (const LiveRef &other : std::as_const(live)) {
            const auto recorded = NativeFileIdentity::fromJson(other.ref.identityJson);
            const bool sameResource = recorded && identity && recorded->sameFile(*identity);
            const bool samePlace = other.ref.key == *key;
            const bool inside = other.ref.scope == QLatin1String("tree")
                && pathkey::covers(other.ref.key, *key);
            if (!samePlace && !inside && !sameResource)
                continue;
            // Another file or folder put at that very name since: new.
            if (samePlace && recorded && identity && !sameResource)
                continue;
            *byPost = other.postId;
            return true;
        }
        // An output a post published and let go since: still its own while
        // it is that very file (another instance may report it late).
        QSqlQuery released(db);
        released.prepare(QStringLiteral("SELECT post_id, native_identity_json FROM post_path_refs "
                                        "WHERE released_at IS NOT NULL AND role IN "
                                        "('nzb','metadata','postinfo') AND path_key=? AND "
                                        "native_identity_json IS NOT NULL"));
        released.addBindValue(*key);
        if (!released.exec())
            return failed(released, error, nullptr);
        while (released.next()) {
            const auto recorded = NativeFileIdentity::fromJson(released.value(1).toString());
            if (recorded && identity && recorded->sameFile(*identity)) {
                *byPost = released.value(0).toLongLong();
                return true;
            }
        }
    }
    return true;
}

bool PostHistoryStore::recordOutputIdentity(qint64 postId,
                                            const QString &role,
                                            const QString &path,
                                            const QString &identityJson,
                                            QString *error)
{
    const auto key = pathkey::of(path, error, pathkey::Last::Entry);
    if (!key)
        return false;
    return _immediateTransaction([&](QSqlDatabase &db, QString *err, bool *contention) {
        // A post this session holds, or none holds: never another's.
        QSqlQuery place(db);
        place.prepare(QStringLiteral(
            "SELECT r.id, r.run_id, r.scope, r.access, COALESCE(r.native_identity_json, '') "
            "FROM post_path_refs r JOIN posts p ON p.id=r.post_id WHERE r.post_id=? AND "
            "r.role=? AND r.path_key=? AND r.released_at IS NULL AND (p.owner_id IS NULL OR "
            "p.owner_id=?)"));
        place.addBindValue(postId);
        place.addBindValue(role);
        place.addBindValue(*key);
        place.addBindValue(_ownerId);
        if (!place.exec())
            return failed(place, err, contention);
        // Not its place any more (a folder turned into a link, say): nothing recorded.
        if (!place.next()) {
            fail(err, QStringLiteral("output_not_reserved: %1").arg(*key));
            return false;
        }
        const QString recorded = place.value(4).toString();
        if (recorded.isEmpty() || recorded == identityJson)
            return exec(db,
                        QStringLiteral("UPDATE post_path_refs SET native_identity_json=? "
                                       "WHERE id=?"),
                        { identityJson, place.value(0) },
                        err,
                        contention);
        // Another file about to take that name: the one published there
        // before keeps its identity on a reference let go, still known.
        return exec(db,
                    QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE id=?"),
                    { _now(), place.value(0) },
                    err,
                    contention)
            && exec(db,
                    QStringLiteral("INSERT INTO post_path_refs(post_id, run_id, role, "
                                   "path_key, scope, access, native_identity_json) VALUES(?, "
                                   "?, ?, ?, ?, ?, ?)"),
                    { postId,
                      place.value(1),
                      role,
                      *key,
                      place.value(2),
                      place.value(3),
                      identityJson },
                    err,
                    contention);
    }, error);
}

bool PostHistoryStore::_sourcesAsAdmitted(const PersistedQueueOptions &options, QString *error)
{
    for (const PersistedSource &source : options.sources) {
        const auto admitted = options.admittedSources.constFind(source.path);
        if (admitted == options.admittedSources.cend())
            continue;
        // The entry itself too: a folder moved over the link that led to it
        // is the same folder, not the same source (review 77.1).
        if (!PathIdentity::of(source.path).unchanged(*admitted)) {
            _refused = queue::CommitRefusal::SourceChanged;
            if (error)
                *error = QStringLiteral("source_changed: %1").arg(source.path);
            return false;
        }
    }
    return true;
}

bool PostHistoryStore::_sourceRefs(const PersistedQueueOptions &options,
                                   QList<PathRef> *refs,
                                   QString *error)
{
    refs->clear();
    // Deleted after the post, or renamed aside by an obfuscation: no reader
    // nor writer of another post may meet them.
    const bool mutated = sourcesMutated(options);
    for (const PersistedSource &source : options.sources) {
        const auto key = pathkey::of(source.path, error);
        if (!key)
            return false;
        PathRef ref;
        ref.role = QStringLiteral("source");
        ref.key = *key;
        ref.scope = source.isDir ? QStringLiteral("tree") : QStringLiteral("exact");
        ref.access = mutated ? QStringLiteral("destructive") : QStringLiteral("read");
        // The resource itself, a link followed: another name of it (a hard
        // link, a link) is the same source; a folder or file put at its name
        // since is not (lot C5.11).
        if (const auto identity = resourceIdentity(source.path))
            ref.identityJson = identity->toJson();
        *refs << ref;
        // A link removed or renamed is the link itself, not where it leads.
        if (!mutated)
            continue;
        const auto entry = pathkey::of(source.path, error, pathkey::Last::Entry);
        if (!entry)
            return false;
        if (*entry != *key) {
            PathRef link;
            link.role = ref.role;
            link.key = *entry;
            link.scope = QStringLiteral("exact");
            link.access = ref.access;
            *refs << link;
        }
    }
    return true;
}

bool PostHistoryStore::_chooseDestination(QSqlDatabase &db,
                                          PostingJobOptions &job,
                                          const QList<PathRef> &ownSources,
                                          QList<PathRef> *refs,
                                          QString *error)
{
    if (job.nzbFilePath.isEmpty())
        return _destinationRefs(job, refs, error);
    QList<LiveRef> live;
    if (!readLive(db, &live, error, nullptr))
        return false;
    for (const PathRef &source : ownSources)
        live << LiveRef{ 0, 0, source };
    const QString asked = absoluteAsWritten(job.nzbFilePath);
    // A folder another post (or this one) reads or deletes whole: no name in
    // it would do, nothing is tried.
    const qsizetype slash = asked.lastIndexOf(QLatin1Char('/'));
    if (const auto folder = pathkey::of(slash > 0 ? asked.left(slash) : asked, error); folder) {
        for (const LiveRef &other : std::as_const(live))
            if (other.ref.scope == QLatin1String("tree")
                && pathkey::covers(other.ref.key, *folder)) {
                _refused = queue::CommitRefusal::Conflict;
                fail(error,
                     QStringLiteral("path_reserved: %1 (%2 of post %3)")
                         .arg(*folder, other.ref.role)
                         .arg(other.postId));
                return false;
            }
    } else {
        return false;
    }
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
        // Replacing was agreed for the name asked, never for one tried after
        // it was taken (review 81.1).
        if (occupied && (!job.overwriteNzb || n > 0))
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
            if (n > 0)
                job.overwriteNzb = false; // agreed for the name asked only (82.1)
            return true;
        }
    }
    fail(error, QStringLiteral("nzb_destination_exhausted: %1").arg(job.nzbFilePath));
    return false;
}

static bool readsFolder(const PersistedQueueOptions &options)
{
    return std::any_of(options.sources.cbegin(),
                       options.sources.cend(),
                       [](const PersistedSource &source) { return source.isDir; });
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
    post.prepare(QStringLiteral("SELECT p.status, p.nzb_path, q.options_json FROM posts p LEFT "
                                "JOIN post_queue q ON q.post_id=p.id WHERE p.id=?"));
    post.addBindValue(entry.postId);
    if (!post.exec())
        return failed(post, error, nullptr);
    // Once transferred, a post keeps the places it was given.
    if (!post.next() || post.value(0).toString() != QLatin1String("queued"))
        return true;
    QSqlQuery held(db);
    held.prepare(QStringLiteral("SELECT DISTINCT role FROM post_path_refs WHERE post_id=? AND "
                                "released_at IS NULL AND role IN ('nzb','metadata','source')"));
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
    const bool destinationKept = post.value(1).toString() == job.nzbFilePath
        && (roles - QSet<QString>{ QStringLiteral("source") }) == wanted;
    // Its sources as recorded with the entry, or none recorded (an older base).
    const auto stored = optionscodec::decode(
        QJsonDocument::fromJson(post.value(2).toString().toUtf8()).object());
    const bool sameSources = (entry.options.sources.isEmpty()
                              || roles.contains(QStringLiteral("source")))
        && stored.ok() && stored.options.sources == entry.options.sources;
    // No longer deleted, they are still the ones recorded at the admission: a
    // folder's inventory stays, it tells what was added there since, and what
    // a tool under way reads is still held.
    const bool deletionTakenBack = sameSources && stored.options.job.delFilesAfterPost
        && !entry.options.job.delFilesAfterPost;
    if (deletionTakenBack && !sourcesMutated(entry.options)
        && !exec(db,
                 QStringLiteral("UPDATE post_path_refs SET access='read' WHERE post_id=? AND "
                                "released_at IS NULL AND role='source' AND access='destructive'"),
                 { entry.postId },
                 error,
                 nullptr))
        return false;
    if (deletionTakenBack && !readsFolder(entry.options)
        && !exec(db,
                 QStringLiteral("DELETE FROM post_source_inventory WHERE post_id=?"),
                 { entry.postId },
                 error,
                 nullptr))
        return false;
    const bool sourcesKept = deletionTakenBack
        || (sameSources && sourcesMutated(stored.options) == sourcesMutated(entry.options)
            && stored.options.job.delFilesAfterPost == entry.options.job.delFilesAfterPost);
    if (destinationKept && sourcesKept)
        return true;
    QList<PathRef> sources;
    // The sources of the recipe change; those a kept set or a tool still uses stay.
    if (!sourcesKept
        && (!exec(db,
                  QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? AND "
                                 "released_at IS NULL AND role='source' AND NOT (%1)")
                      .arg(sourcesNeeded()),
                  { _now(), entry.postId, entry.postId, entry.postId },
                  error,
                  nullptr)
            || !_sourceRefs(entry.options, &sources, error)
            || !_captureSourceInventory(db, entry.postId, entry.options, error)))
        return false;
    if (!destinationKept) {
        if (!exec(db,
                  QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? AND "
                                 "released_at IS NULL AND role IN ('nzb','metadata')"),
                  { _now(), entry.postId },
                  error,
                  nullptr)
            || !_chooseDestination(db, entry.options.job, sources, refs, error))
            return false;
        entry.name = QFileInfo(entry.options.job.nzbFilePath).completeBaseName();
        *chosen = true;
    }
    *refs << sources;
    return true;
}

namespace
{

//! @p path and, for a folder, all it holds, as they are now: a link, a FIFO,
//! a device or anything that cannot be told is never listed, so never deleted.
bool listEntry(QSqlDatabase &db,
               qint64 postId,
               const QString &path,
               int parent,
               int *sequence,
               QString *error)
{
    NativeFileIdentity entry;
    if (NativeFileIdentity::probe(path, &entry) != NativeFileIdentity::Presence::Present
        || entry.link || (!entry.directory && !QFileInfo(path).isFile()))
        return true;
    const int mine = (*sequence)++;
    if (!exec(db,
              QStringLiteral("INSERT INTO post_source_inventory(post_id, sequence, "
                             "parent_sequence, path, is_dir, native_identity_json) VALUES(?, ?, ?, "
                             "?, ?, ?)"),
              { postId,
                mine,
                parent < 0 ? QVariant(QMetaType::fromType<int>()) : QVariant(parent),
                path,
                entry.directory ? 1 : 0,
                entry.toJson() },
              error,
              nullptr))
        return false;
    if (!entry.directory)
        return true;
    const QStringList names = QDir(path).entryList(QDir::AllEntries | QDir::Hidden | QDir::System
                                                   | QDir::NoDotAndDotDot);
    for (const QString &name : names)
        if (!listEntry(db, postId, path + QLatin1Char('/') + name, mine, sequence, error))
            return false;
    return true;
}

} // namespace

bool PostHistoryStore::_captureSourceInventory(QSqlDatabase &db,
                                               qint64 postId,
                                               const PersistedQueueOptions &options,
                                               QString *error)
{
    if (!exec(db,
              QStringLiteral("DELETE FROM post_source_inventory WHERE post_id=?"),
              { postId },
              error,
              nullptr))
        return false;
    // A post that deletes its sources must know what they were; one that
    // reads a folder, to tell it changed before a new preparation (§5.3).
    if (!options.job.delFilesAfterPost && !readsFolder(options))
        return true;
    int sequence = 0;
    for (const PersistedSource &source : options.sources)
        if (!listEntry(db, postId, QDir::fromNativeSeparators(source.path), -1, &sequence, error))
            return false;
    return true;
}

QList<PostHistoryStore::InventoryEntry> PostHistoryStore::sourceInventory(qint64 postId,
                                                                          QString *error)
{
    QList<InventoryEntry> entries;
    if (!initialize(error))
        return entries;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT sequence, COALESCE(parent_sequence, -1), path, is_dir, "
                             "native_identity_json FROM post_source_inventory WHERE post_id=? "
                             "ORDER BY sequence"));
    q.addBindValue(postId);
    if (!q.exec()) {
        failed(q, error, nullptr);
        return entries;
    }
    while (q.next())
        entries << InventoryEntry{ q.value(0).toInt(),
                                   q.value(1).toInt(),
                                   q.value(2).toString(),
                                   q.value(3).toInt() == 1,
                                   q.value(4).toString() };
    // A scan that broke off is no shorter inventory.
    if (q.lastError().isValid()) {
        failed(q, error, nullptr);
        return {};
    }
    return entries;
}

bool PostHistoryStore::sourcesInUse(qint64 postId,
                                    const QString &postedSet,
                                    bool *inUse,
                                    QString *error)
{
    *inUse = true;
    if (!initialize(error))
        return false;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    // Its set posted whole needs its originals no more, nor a set let go of
    // and kept by nobody; a set kept (keepRar) that posts them still does. A
    // tool not proven stopped may still read them, a move may still hold one.
    q.prepare(QStringLiteral(
        "SELECT EXISTS (SELECT 1 FROM post_artifact_sets s WHERE s.post_id=? AND "
        "s.state<>'discarded' AND (s.tool_state NOT IN ('idle','stopped_verified') OR "
        "(s.artifact_set_id<>? AND NOT (s.state='invalidated' AND s.retained=0) AND EXISTS "
        "(SELECT 1 FROM post_run_artifacts a WHERE a.artifact_set_id=s.artifact_set_id AND "
        "a.role='source')))) OR EXISTS (SELECT 1 FROM post_source_moves WHERE post_id=? AND "
        "state IN ('planned','moved','blocked'))"));
    q.addBindValue(postId);
    q.addBindValue(postedSet);
    q.addBindValue(postId);
    if (!q.exec() || !q.next())
        return failed(q, error, nullptr);
    *inUse = q.value(0).toBool();
    return true;
}

bool PostHistoryStore::_releaseSources(QSqlDatabase &db, qint64 postId, QString *error)
{
    // Out of the queue, owned by no session, and nothing still needs them
    // (sourcesNeeded()): only then (lot C5.9e).
    return exec(db,
                QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? AND "
                               "role='source' AND released_at IS NULL AND NOT EXISTS (SELECT 1 "
                               "FROM post_queue WHERE post_id=?) AND EXISTS (SELECT 1 FROM posts "
                               "WHERE id=? AND owner_id IS NULL) AND NOT (%1)")
                    .arg(sourcesNeeded()),
                { _now(), postId, postId, postId, postId, postId },
                error,
                nullptr);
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
                nullptr)
        && _releaseSources(db, postId, error);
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
        // A set's folder goes with its set, never with the post's other places;
        // sources something still uses stay.
        return exec(db,
                    QStringLiteral("UPDATE post_path_refs SET released_at=? WHERE post_id=? "
                                   "AND released_at IS NULL AND role<>'workspace' AND NOT "
                                   "(role='source' AND (%1))")
                        .arg(sourcesNeeded()),
                    { _now(), postId, postId, postId },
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
    // Cut short: none is taken for the whole list (lot C6.5).
    if (q.lastError().isValid()) {
        fail(error, q.lastError().text());
        refs.clear();
    }
    return refs;
}

std::optional<qint64> PostHistoryStore::placeHeldByNewer(const QString &path,
                                                         bool tree,
                                                         bool destructive,
                                                         QString *error)
{
    if (!initialize(error))
        return std::nullopt;
    QSqlDatabase db = _database(error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT r.post_id, r.role, r.path_key, r.scope, r.access, "
                             "r.native_identity_json FROM post_path_refs r JOIN posts p ON "
                             "p.id=r.post_id WHERE r.released_at IS NULL AND %1 ORDER BY r.id")
                  .arg(foreignPostSql(QStringLiteral("p"))));
    if (!q.exec()) {
        fail(error, q.lastError().text());
        return std::nullopt;
    }
    QList<LiveRef> held;
    while (q.next()) {
        LiveRef r;
        r.postId = q.value(0).toLongLong();
        r.ref.role = q.value(1).toString();
        r.ref.key = q.value(2).toString();
        r.ref.scope = q.value(3).toString();
        r.ref.access = q.value(4).toString();
        r.ref.identityJson = q.value(5).toString();
        held << r;
    }
    if (q.lastError().isValid()) {
        fail(error, q.lastError().text());
        return std::nullopt;
    }
    // A history no newer ngPost left a place in: @p path is never even read.
    if (held.isEmpty())
        return 0;
    // The name itself (what a rename replaces) and where a link there leads
    // (what QSaveFile or a recursive removal reaches through it).
    const auto entry = pathkey::of(path, error, pathkey::Last::Entry);
    const auto target = entry ? pathkey::of(path, error) : std::nullopt;
    if (!target)
        return std::nullopt;
    PathRef wanted;
    wanted.scope = tree ? QStringLiteral("tree") : QStringLiteral("exact");
    wanted.access = destructive ? QStringLiteral("destructive") : QStringLiteral("write");
    if (const auto identity = resourceIdentity(path))
        wanted.identityJson = identity->toJson();
    // Below a held place too: writing there would make a folder of it.
    for (const QString &key : { *entry, *target }) {
        wanted.key = key;
        for (const LiveRef &r : std::as_const(held))
            if (pathRefsConflict(wanted, r.ref) || pathkey::covers(r.ref.key, key))
                return r.postId;
    }
    return 0;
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
    if (recorded && recorded->path == path) {
        next.identityJson = recorded->identityJson;
        // Every one maybe published but never confirmed stays known as its
        // own until a publication is confirmed (lot C6.5).
        next.earlierJsons = recorded->earlierJsons;
        if (!recorded->pendingJson.isEmpty() && !next.earlierJsons.contains(recorded->pendingJson))
            next.earlierJsons.prepend(recorded->pendingJson);
        while (next.earlierJsons.size() > NzbPublication::kMaxEarlier)
            next.earlierJsons.removeLast();
    }
    next.pendingJson = identityJson;
    return _writeNzbPublication(postId, next, error);
}

bool PostHistoryStore::withdrawNzbStaging(qint64 postId,
                                          const QString &path,
                                          const QString &identityJson,
                                          QString *error)
{
    QString err;
    auto recorded = nzbPublication(postId, &err);
    if (!err.isEmpty()) {
        fail(error, err);
        return false;
    }
    if (!recorded || recorded->path != path || recorded->pendingJson != identityJson)
        return true; // another attempt's since: left as it is
    recorded->pendingJson.clear();
    return _writeNzbPublication(postId, *recorded, error);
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
                                   { QStringLiteral("pending"), publication.pendingJson },
                                   { QStringLiteral("earlier"),
                                     QJsonArray::fromStringList(publication.earlierJsons) } })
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
    const QJsonArray earlier = o.value(QStringLiteral("earlier")).toArray();
    for (qsizetype i = 0; i < earlier.size(); ++i)
        if (const QString json = earlier.at(i).toString(); !json.isEmpty())
            publication.earlierJsons << json;
    return publication;
}
