// Copyright (C) 2024-2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Structured posting history for ngPost.
//
//========================================================================

#include "history/PostHistoryStore.h"
#include "queue/OwnerLock.h"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDebug>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QUrl>
#include <QUuid>

#include <iterator>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <QTextStream>
#include <QThread>
#include <utility>

namespace
{

constexpr int kSqliteBusyTimeoutMs = 5000;

#ifdef NGPOST_TESTING
int sSqliteBusyTimeoutMs = kSqliteBusyTimeoutMs;
#endif

//! A shorter wait asked for this thread's next statements (withBusyTimeout).
thread_local int tBusyTimeoutOverrideMs = 0;

int sqliteBusyTimeoutMs()
{
    if (tBusyTimeoutOverrideMs > 0)
        return tBusyTimeoutOverrideMs;
#ifdef NGPOST_TESTING
    return sSqliteBusyTimeoutMs;
#else
    return kSqliteBusyTimeoutMs;
#endif
}

QString nowIso()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
}

//! A day of the user as the history dates its posts, in UTC: from its first
//! second to its last one.
QString dayBegins(const QString &day)
{
    const QString utc =
        QDate::fromString(day, Qt::ISODate).startOfDay().toUTC().toString(Qt::ISODate);
    return utc.isEmpty() ? day : utc;
}

QString dayEnds(const QString &day)
{
    const QString utc =
        QDate::fromString(day, Qt::ISODate).endOfDay().toUTC().toString(Qt::ISODate);
    return utc.isEmpty() ? day + QStringLiteral("T23:59:59") : utc;
}

QString joinGroups(const QStringList &groups)
{
    return groups.join(QStringLiteral(","));
}

void setError(QString *error, const QSqlQuery &q)
{
    if (error)
        *error = q.lastError().text();
}

void setError(QString *error, const QSqlDatabase &db)
{
    if (error)
        *error = db.lastError().text();
}

//! The write lock first, then the schema is read (lot C6.2): two ngPost
//! starting together never both read the old schema and migrate it, the
//! second waits (busy_timeout) and finds it migrated.
bool beginSchemaWrite(QSqlDatabase &db, QString *error)
{
    QSqlQuery begin(db);
    if (begin.exec(QStringLiteral("BEGIN IMMEDIATE")))
        return true;
    setError(error, begin);
    return false;
}

//! Restrict the history database to its owner.
//!
//! It holds every archive password when HISTORY_STORE_PASSWORDS is on -- which
//! is the default -- so it is as sensitive as any credential file, yet the
//! SQLite driver creates it with the process umask, typically world readable.
//! The -wal and -shm sidecars carry committed rows too, so they get the same
//! treatment; they only exist once WAL is established, hence the call site.
//!
//! Best effort by design: a database on a filesystem with no Unix permissions
//! (a network share, exFAT, Windows) must keep working. A failure here is
//! reported to the log, never turned into a history subsystem failure.
void restrictHistoryDbPermissions(const QString &dbPath)
{
    if (dbPath.isEmpty() || dbPath == QStringLiteral(":memory:"))
        return;
    const QFileDevice::Permissions ownerOnly =
        QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    for (const QString &suffix : { QString(), QStringLiteral("-wal"), QStringLiteral("-shm") }) {
        const QString path = dbPath + suffix;
        QFileInfo const info(path);
        if (!info.exists() || info.permissions() == ownerOnly)
            continue;
        if (!QFile::setPermissions(path, ownerOnly)) {
            qWarning().noquote()
                << QStringLiteral("[PostHistoryStore] could not restrict '%1' to its owner; "
                                  "it may be readable by other users of this machine")
                       .arg(path);
        }
    }
}

//! synchronous=FULL (see dbFor()), then the mode SQLite reports; nullopt
//! when it could not be set or read.
std::optional<int> fullSynchronous(QSqlDatabase &db, QString *error)
{
    QSqlQuery pragma(db);
    if (!pragma.exec(QStringLiteral("PRAGMA synchronous=FULL"))) {
        setError(error, pragma);
        return std::nullopt;
    }
    if (!pragma.exec(QStringLiteral("PRAGMA synchronous")) || !pragma.next()) {
        if (error) {
            const QString sqlError = pragma.lastError().text();
            *error = sqlError.isEmpty()
                ? QStringLiteral("SQLite did not return its synchronous mode")
                : sqlError;
        }
        return std::nullopt;
    }
    return pragma.value(0).toInt();
}

//! @p existing: a file already there, never created by this very opening. Not
//! over a network share, whose server an SQLite URI cannot name.
QSqlDatabase dbFor(const QString &connectionName,
                   const QString &dbPath,
                   QString *error,
                   bool existing = false)
{
    QSqlDatabase db;
    if (QSqlDatabase::contains(connectionName))
        db = QSqlDatabase::database(connectionName, false);
    else {
        db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(dbPath);
        if (existing && !QDir::fromNativeSeparators(dbPath).startsWith(QLatin1String("//"))) {
            db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_URI"));
            db.setDatabaseName(QString::fromLatin1(QUrl::fromLocalFile(dbPath).toEncoded())
                               + QStringLiteral("?mode=rw"));
        }
    }

    const bool openedNow = !db.isOpen();
    if (openedNow && !db.open()) {
        setError(error, db);
        return db;
    }

    QSqlQuery pragma(db);
    // journal_mode needs an exclusive lock when the database is not already
    // in WAL mode. Give a short-lived reader a chance to finish before the
    // mode switch, but do not assume that waiting guarantees the switch.
    const QString busyTimeout = QStringLiteral("PRAGMA busy_timeout=%1").arg(sqliteBusyTimeoutMs());
    if (!pragma.exec(busyTimeout)) {
        setError(error, pragma);
        db.close();
        return db;
    }

    if (openedNow) {
        QString journalMode;
        QString walFailure;
        if (pragma.exec(QStringLiteral("PRAGMA journal_mode=WAL")) && pragma.next()) {
            journalMode = pragma.value(0).toString();
        } else {
            walFailure = pragma.lastError().text();
            if (walFailure.isEmpty())
                walFailure = QStringLiteral("no journal mode returned");
        }
        pragma.finish();

        // FULL in every journal mode. The queue manager commits its control
        // transactions (admissions, order, runs) and, before renaming a
        // source, the journal that lets it put the file back: under WAL with
        // NORMAL, a power cut may lose the last of them, and with them the
        // only record of where a user's file went (plan_queue.md §5.1). The
        // article flush already commits in batches, so the extra fsync is
        // paid per batch, not per article.
        const bool walEnabled = journalMode.compare(QStringLiteral("wal"), Qt::CaseInsensitive)
            == 0;
        const int expectedSynchronous = 2;
        const std::optional<int> synchronous = fullSynchronous(db, error);
        if (!synchronous) {
            db.close();
            return db;
        }
        const int effectiveSynchronous = *synchronous;

        restrictHistoryDbPermissions(dbPath);
        // Only a *weaker* setting breaks the durability this code reasons
        // about. A build that reports EXTRA where FULL was asked is safer, not
        // broken, and losing the whole history over it would turn a preference
        // into a hard failure of a subsystem the post does not depend on.
        if (effectiveSynchronous < expectedSynchronous) {
            if (error) {
                *error = QStringLiteral("SQLite synchronous mode is %1, expected at least %2")
                             .arg(effectiveSynchronous)
                             .arg(expectedSynchronous);
            }
            db.close();
            return db;
        }
        if (effectiveSynchronous != expectedSynchronous) {
            qWarning().noquote()
                << QStringLiteral("[PostHistoryStore] SQLite reports synchronous=%1 where %2 "
                                  "was requested; continuing with the stronger setting")
                       .arg(effectiveSynchronous)
                       .arg(expectedSynchronous);
        }

        if (!walEnabled && dbPath != QStringLiteral(":memory:")) {
            const QString reason = journalMode.isEmpty()
                ? walFailure
                : QStringLiteral("journal_mode=%1").arg(journalMode);
            qWarning().noquote()
                << QStringLiteral("[PostHistoryStore] WAL unavailable for '%1' (%2); "
                                  "using synchronous=FULL")
                       .arg(dbPath, reason);
        }
    }
    pragma.exec(QStringLiteral("PRAGMA foreign_keys=ON"));
    pragma.finish();
    // Every connection of this version, whichever thread opened it, refuses
    // to change what a newer ngPost marked (before its migration, the history
    // has no marker yet: _execSchema() installs them once it has).
    if (openedNow && PostHistoryStore::hasForeignMarker(db)
        && !PostHistoryStore::installForeignGuards(db, error))
        db.close();
    return db;
}

QString valueString(const QSqlQuery &q, const char *name)
{
    return q.value(q.record().indexOf(QString::fromLatin1(name))).toString();
}

qint64 valueI64(const QSqlQuery &q, const char *name)
{
    return q.value(q.record().indexOf(QString::fromLatin1(name))).toLongLong();
}

int valueInt(const QSqlQuery &q, const char *name)
{
    return q.value(q.record().indexOf(QString::fromLatin1(name))).toInt();
}

bool valueBool(const QSqlQuery &q, const char *name)
{
    return q.value(q.record().indexOf(QString::fromLatin1(name))).toInt() != 0;
}

qint64 storedPayloadPos(qint64 pos, qint64 bytes)
{
    return bytes > 0 ? pos : 0;
}

qint64 storedPayloadBytes(qint64 bytes)
{
    return bytes > 0 ? bytes : 0;
}

qint64 ceilDividePositive(qint64 numerator, qint64 denominator)
{
    if (numerator <= 0 || denominator <= 0)
        return 0;
    return numerator / denominator + (numerator % denominator ? 1 : 0);
}

//! Resolve the byte boundary of an old post without guessing. A non-final
//! recorded part or the position of any part after the first proves the exact
//! value. Once a candidate exists, the file sizes, recorded article counts and
//! every known payload boundary must all agree with it.
qint64 resolveArticleSizeBytes(const PostHistoryStore::PostDetails &details,
                               qint64 storedArticleSize)
{
    qint64 candidate = storedArticleSize > 0 ? storedArticleSize : 0;
    bool allFilesHaveOneArticle = !details.files.isEmpty();
    qint64 largestSingleArticle = 0;

    auto acceptCandidate = [&candidate](qint64 value) {
        if (value <= 0)
            return false;
        if (candidate > 0 && candidate != value)
            return false;
        candidate = value;
        return true;
    };

    for (const PostHistoryStore::FileSummary &file : details.files) {
        if (file.sizeBytes <= 0 || file.totalArticles <= 0)
            return -1;
        allFilesHaveOneArticle = allFilesHaveOneArticle && file.totalArticles == 1;
        if (file.totalArticles == 1 && file.sizeBytes > largestSingleArticle)
            largestSingleArticle = file.sizeBytes;

        const QList<PostHistoryStore::ArticleSummary> articles =
            details.articlesByFile.value(file.id);
        for (const PostHistoryStore::ArticleSummary &article : articles) {
            if (article.part <= 0 || article.part > file.totalArticles
                || article.pos < 0 || article.bytes < 0)
                return -1;

            // Every non-final part has exactly the configured payload size.
            if (article.bytes > 0 && article.part < file.totalArticles
                && !acceptCandidate(article.bytes))
                return -1;

            // Old rows sometimes have bytes but a default pos=0. A positive
            // position, however, proves the boundary exactly.
            if (article.pos > 0 && article.part > 1) {
                const qint64 previousParts = article.part - 1;
                if (article.pos % previousParts != 0
                    || !acceptCandidate(article.pos / previousParts))
                    return -1;
            }
        }
    }

    // With only one-part files, the largest file size is a safe boundary even
    // if the original configured value was larger: every file is still read as
    // the same single payload. Multi-part posts require exact evidence.
    if (candidate <= 0) {
        if (!allFilesHaveOneArticle || largestSingleArticle <= 0)
            return -1;
        candidate = largestSingleArticle;
    }

    for (const PostHistoryStore::FileSummary &file : details.files) {
        if (ceilDividePositive(file.sizeBytes, candidate) != file.totalArticles)
            return -1;

        const QList<PostHistoryStore::ArticleSummary> articles =
            details.articlesByFile.value(file.id);
        for (const PostHistoryStore::ArticleSummary &article : articles) {
            const qint64 expectedPos = candidate * static_cast<qint64>(article.part - 1);
            const qint64 expectedBytes = qMin(candidate, file.sizeBytes - expectedPos);
            if (expectedBytes <= 0)
                return -1;
            if (article.pos > 0 && article.pos != expectedPos)
                return -1;
            if (article.bytes > 0 && article.bytes != expectedBytes)
                return -1;
        }
    }
    return candidate;
}

//! SQLite's in-memory database: no file, nothing to resolve.
bool inMemory(const QString &dbPath)
{
    return dbPath == QLatin1String(":memory:");
}

//! The file SQLite opens for @p configured, as SQLite itself resolves its
//! name (links, ".." and all): asked to it on a bare connection, no pragma
//! run, no page read (lot C6.2). The history is then always opened, and the
//! queue's locks always live, by that one name.
//! With @p readOnly, never created.
std::optional<QString> sqliteFileOf(const QString &configured, QString *error, bool readOnly)
{
    const QString name = QStringLiteral("ngpost_history_probe_%1")
                             .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    std::optional<QString> file;
    {
        QSqlDatabase probe = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        probe.setDatabaseName(configured);
        if (readOnly)
            probe.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (!probe.open()) {
            setError(error, probe);
        } else {
            QSqlQuery list(probe);
            if (!list.exec(QStringLiteral("PRAGMA database_list")))
                setError(error, list);
            while (list.isActive() && list.next())
                if (list.value(1).toString() == QLatin1String("main"))
                    file = list.value(2).toString();
            if (!file && error && error->isEmpty())
                *error = QStringLiteral("SQLite named no file for %1").arg(configured);
        }
        probe.close();
    }
    QSqlDatabase::removeDatabase(name);
    return file;
}

//! The folder of a new database, made only when the name says plainly where:
//! never from Qt's reading of "..", which takes "link/.." for the link's own
//! folder where SQLite reads the target's. Whether it could be made only
//! explains a refusal: SQLite decides (Qt may fail where SQLite does not).
QString databaseFolderTrouble(const QString &configured)
{
    const QStringList names = QDir::fromNativeSeparators(configured).split(QLatin1Char('/'));
    if (names.contains(QStringLiteral("..")) || configured.startsWith(QLatin1Char(':')))
        return {};
    const QFileInfo fi(configured);
    if (fi.absoluteDir().exists() || fi.absoluteDir().mkpath(QStringLiteral(".")))
        return {};
    return QStringLiteral("cannot create history database directory: %1").arg(fi.absolutePath());
}

#ifdef Q_OS_WIN
//! The final name of the file at @p path, as Win32 itself names it once open:
//! a short 8.3 name made long, links resolved, a ".lnk" left a file. Empty
//! when it cannot be told.
QString finalNameOf(const QString &path)
{
    const HANDLE handle = ::CreateFileW(reinterpret_cast<const wchar_t *>(
                                            QDir::toNativeSeparators(path).utf16()),
                                        0,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS,
                                        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    wchar_t name[32768] = {};
    const DWORD length = ::GetFinalPathNameByHandleW(handle,
                                                     name,
                                                     DWORD(std::size(name)),
                                                     FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    ::CloseHandle(handle);
    if (length == 0 || length >= std::size(name))
        return {};
    const QString verbatim = QString::fromWCharArray(name, int(length));
    QString final = verbatim;
    if (final.startsWith(QLatin1String("\\\\?\\UNC\\")))
        final = QStringLiteral("\\\\") + final.mid(8);
    else if (final.startsWith(QLatin1String("\\\\?\\")))
        final = final.mid(4);
    // Without its prefix, Win32 normalizes a name again (a final dot or space
    // dropped...): kept verbatim unless the plain name leads to this very one.
    if (final != verbatim) {
        const HANDLE plain = ::CreateFileW(reinterpret_cast<const wchar_t *>(final.utf16()),
                                           0,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr,
                                           OPEN_EXISTING,
                                           FILE_FLAG_BACKUP_SEMANTICS,
                                           nullptr);
        wchar_t again[32768] = {};
        const DWORD againLength = plain == INVALID_HANDLE_VALUE
            ? 0
            : ::GetFinalPathNameByHandleW(plain,
                                          again,
                                          DWORD(std::size(again)),
                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (plain != INVALID_HANDLE_VALUE)
            ::CloseHandle(plain);
        if (QString::fromWCharArray(again, int(againLength)) != verbatim)
            return verbatim;
    }
    return final;
}
#endif

//! The name a history database is opened by (lot C6.2): the file SQLite
//! opens for @p configured, as SQLite names it, refused when that name could
//! not be read back as it is, when the file has several hard links, or, on
//! Windows, when it is not the file's final name (a link, a junction, a short
//! 8.3 name). Empty for a database SQLite keeps in no file.
//! With @p readOnly, neither it nor its folder is ever created.
std::optional<QString> databaseFileOf(const QString &configured,
                                      QString *error,
                                      bool readOnly = false)
{
    const QString folderTrouble = readOnly ? QString() : databaseFolderTrouble(configured);
    std::optional<QString> file = sqliteFileOf(configured, error, readOnly);
    if (!file) {
        if (error && !folderTrouble.isEmpty())
            *error = folderTrouble; // why SQLite could not open it, most likely
        return file;
    }
    if (file->isEmpty())
        return file;
#ifdef Q_OS_WIN
    // Win32 opens a link, a junction or a short 8.3 name as written: SQLite
    // would then keep a journal of its own under that name, as for a hard
    // link. Only the final name is ever opened (lot C6.2).
    const QString final = finalNameOf(*file);
    if (final.isEmpty()) {
        if (error)
            *error = QStringLiteral("cannot tell the final name of the history database %1")
                         .arg(*file);
        return std::nullopt;
    }
    // A name differing only by case is the same name (NTFS ignores case),
    // unless it is itself a link: a case-sensitive folder may hold
    // "history.sqlite" leading to "History.sqlite".
    bool link = false; // the file, or any folder on its way (a junction)
    const QStringList names = QDir::fromNativeSeparators(*file).split(QLatin1Char('/'));
    for (qsizetype count = 2; count <= names.size() && !link; ++count) {
        const DWORD attributes = ::GetFileAttributesW(reinterpret_cast<const wchar_t *>(
            QDir::toNativeSeparators(names.mid(0, count).join(QLatin1Char('/'))).utf16()));
        link = attributes != INVALID_FILE_ATTRIBUTES
            && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    }
    if (final != *file && (link || final.compare(*file, Qt::CaseInsensitive) != 0)) {
        if (error) {
            *error = QStringLiteral("the history database %1 is reached by another name than "
                                    "its own: set POST_DB to %2")
                         .arg(*file, final);
            for (const char *suffix : { "-wal", "-journal" })
                if (QFileInfo(*file + QLatin1String(suffix)).size() > 0)
                    *error += QStringLiteral(" (first, with no other program using this "
                                             "database, let the ngPost that left %1%2 open it "
                                             "once by that name and close it, until %1%2 is "
                                             "gone)")
                                  .arg(*file, QLatin1String(suffix));
        }
        return std::nullopt;
    }
#endif
    // A byte that is no UTF-8 reaches us as U+FFFD, as a real U+FFFD would:
    // the name could then lead to another file than the one SQLite opened.
    // Refused, whatever exists under it.
    if (file->contains(QChar::ReplacementCharacter)) {
        if (error)
            *error = QStringLiteral("cannot open the history database %1: its name cannot be "
                                    "read back as it is")
                         .arg(configured);
        return std::nullopt;
    }
    // Several names for one database (hard links): SQLite keeps a journal per
    // name, so opening it by another name than a crashed run did can lose or
    // damage what that journal holds, and the queue's locks of two names never
    // meet. Never opened.
    if (queue::OwnerLock::hardLinks(*file) > 1) {
        if (error)
            *error = QStringLiteral("the history database %1 has several hard links: ngPost "
                                    "never opens it")
                         .arg(*file);
        return std::nullopt;
    }
    return file;
}

} // namespace

std::optional<QString> PostHistoryStore::_existingDatabaseFile(const QString &configured,
                                                               QString *error)
{
    return databaseFileOf(configured, error, true);
}

PostHistoryStore::PostHistoryStore(const QString &dbPath, bool storePasswords)
    : _dbPath(dbPath)
    , _configuredPath(dbPath)
    , _storePasswords(storePasswords)
    , _initialized(false)
    , _initializedDbPath()
{
}

PostHistoryStore::~PostHistoryStore()
{
    closeConnection();
}

#ifdef NGPOST_TESTING
void PostHistoryStore::setBusyTimeoutForTest(int milliseconds)
{
    sSqliteBusyTimeoutMs = qMax(0, milliseconds);
}

void PostHistoryStore::resetBusyTimeoutForTest()
{
    sSqliteBusyTimeoutMs = kSqliteBusyTimeoutMs;
}
#endif

void PostHistoryStore::configure(const QString &dbPath, bool storePasswords)
{
    // Asked for at each write: the connection has nothing to do with it.
    _storePasswords = storePasswords;
    if (_configuredPath == dbPath)
        return;
    closeConnection();
    _initialized = false;
    _initializedDbPath.clear();
    _configuredPath = dbPath;
    _dbPath = dbPath; // until SQLite names its file (initialize())
}

void PostHistoryStore::closeConnection()
{
    const QString connection = _connectionName();
    _initialized = false;
    _initializedDbPath.clear();

    if (!QSqlDatabase::contains(connection))
        return;

    {
        QSqlDatabase db = QSqlDatabase::database(connection, false);
        if (db.isOpen())
            db.close();
    }
    QSqlDatabase::removeDatabase(connection);
}

QString PostHistoryStore::dbPath() const
{
    return _dbPath;
}

QString PostHistoryStore::databaseFile() const
{
    return _initialized && _fileBacked ? _dbPath : QString();
}

bool PostHistoryStore::storePasswords() const
{
    return _storePasswords;
}

QString PostHistoryStore::_connectionName() const
{
    return QStringLiteral("ngpost_history_%1_%2")
        .arg(reinterpret_cast<quintptr>(this))
        .arg(reinterpret_cast<quintptr>(QThread::currentThreadId()));
}

bool PostHistoryStore::initialize(QString *error)
{
    if (_initialized && _initializedDbPath == _dbPath)
        return true;

    if (_configuredPath.isEmpty()) {
        if (error)
            *error = QStringLiteral("empty history database path");
        return false;
    }
    // From scratch: a connection a failed attempt left open, to a file the
    // name may no longer lead to, is never used again (lot C6.2).
    closeConnection();
    _dbPath = _configuredPath;
    _fileBacked = false;
    // A path, never an SQLite URI: its options would be lost at the reopening
    // by the file's name alone.
    if (_configuredPath.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)) {
        if (error)
            *error = QStringLiteral("POST_DB must be a file path, not an SQLite URI: %1")
                         .arg(_configuredPath);
        return false;
    }
    if (!inMemory(_configuredPath)) {
        const std::optional<QString> file = databaseFileOf(_configuredPath, error, _existingOnly);
        if (!file)
            return false;
        if (!file->isEmpty()) {
            _dbPath = *file;
            _fileBacked = true;
        }
        // The file that was read, by its one name, not one its name leads to
        // since: said before it is opened, which could change it.
        if (_existingOnly && _dbPath != _configuredPath) {
            if (error)
                *error = QStringLiteral("lock_space_mismatch: %1 is there, %2 was read")
                             .arg(_dbPath, _configuredPath);
            return false;
        }
    }

    // A failure leaves its connection for what it can tell (its pragmas); the
    // next attempt closes it first.
    if (!_execSchema(error))
        return false;

    _initialized = true;
    _initializedDbPath = _dbPath;
    return true;
}

bool PostHistoryStore::_exec(const QString &sql, QString *error)
{
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.isOpen())
        return false;
    QSqlQuery q(db);
    if (!q.exec(sql)) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::_execSchema(QString *error)
{
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error, _existingOnly);
    if (!db.isOpen())
        return false;

    if (!beginSchemaWrite(db, error))
        return false;
    // What wrote the history, read once before any DDL touches it: a newer
    // ngPost's history is refused unless it says this version may write it,
    // and then it is checked, never changed (docs/history-schema-evolution.md).
    SchemaStamp stamp;
    if (!_readSchemaStamp(db, &stamp, error) || !_refuseFutureSchema(stamp, error)) {
        db.rollback();
        return false;
    }
    if (_existingOnly && stamp.version < kSchemaVersion) {
        if (error)
            *error = QStringLiteral("this history is not of this version any more");
        db.rollback();
        return false;
    }
    // One the ngPost that wrote it could not open any more afterwards: only
    // upgrade(), which the user agreed to, converts it.
    const std::optional<bool> asks = _upgradeAgreed ? false : _upgradeAsks(db, stamp, error);
    if (!asks || *asks) {
        if (asks && error)
            *error = QStringLiteral("%1: an older ngPost wrote this history (schema v%2)")
                         .arg(QLatin1String(historyupgrade::kUpgradeRequired))
                         .arg(stamp.version);
        db.rollback();
        return false;
    }
    // One only opened as it is: whole already, or refused.
    const bool shaped = _existingOnly || (stamp.hasVersion && stamp.version > kSchemaVersion)
        ? _checkCurrentShape(db, error)
        : _createAndMigrate(db, error);
    if (!shaped) {
        db.rollback();
        return false;
    }

    if (!db.commit()) {
        setError(error, db);
        db.rollback(); // never a migration left open on this connection
        return false;
    }
    // This connection was opened before the marker column may have existed.
    if (!installForeignGuards(db, error)) {
        db.close();
        return false;
    }
    return true;
}

namespace
{

//! Posts, their groups, files and articles: the tables of schema v1.
QStringList postTables()
{
    return {
        QStringLiteral("CREATE TABLE IF NOT EXISTS schema_meta ("
                       "key TEXT PRIMARY KEY, value TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS posts ("
                       "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                       "created_at TEXT NOT NULL,"
                       "started_at TEXT,"
                       "finished_at TEXT,"
                       "nzb_name TEXT NOT NULL,"
                       "nzb_path TEXT,"
                       "status TEXT NOT NULL,"
                       "size_bytes INTEGER DEFAULT 0,"
                       "avg_speed TEXT,"
                       "nb_files INTEGER DEFAULT 0,"
                       "nb_articles INTEGER DEFAULT 0,"
                       "nb_failed_articles INTEGER DEFAULT 0,"
                       "rar_name TEXT,"
                       "rar_pass TEXT,"
                       "has_password INTEGER DEFAULT 0,"
                       "password_stored INTEGER DEFAULT 0,"
                       "password_origin TEXT,"
                       "from_addr TEXT,"
                       "do_compress INTEGER DEFAULT 0,"
                       "do_par2 INTEGER DEFAULT 0,"
                       "obfuscate_articles INTEGER DEFAULT 0,"
                       "obfuscate_file_name INTEGER DEFAULT 0,"
                       "resume_state TEXT,"
                       "resume_reason TEXT)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_groups ("
                       "post_id INTEGER NOT NULL,"
                       "group_name TEXT NOT NULL,"
                       "FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE CASCADE)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_files ("
                       "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                       "post_id INTEGER NOT NULL,"
                       "ordinal INTEGER NOT NULL,"
                       "original_path TEXT,"
                       "posted_name TEXT,"
                       "size_bytes INTEGER DEFAULT 0,"
                       "mtime_epoch INTEGER DEFAULT 0,"
                       "total_articles INTEGER DEFAULT 0,"
                       "groups_text TEXT,"
                       "status TEXT NOT NULL,"
                       "FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE CASCADE,"
                       "UNIQUE(post_id, ordinal))"),
        // post_articles is WITHOUT ROWID: the rows live in the (file_id, part)
        // key itself. It is the largest table in the database and every hot
        // query on it is keyed that way, so a rowid table paid for a full
        // second copy of the key in an automatic index, plus a hop through
        // that index to reach the row on each upsert.
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_articles ("
                       "file_id INTEGER NOT NULL,"
                       "part INTEGER NOT NULL,"
                       "pos INTEGER DEFAULT 0,"
                       "bytes INTEGER DEFAULT 0,"
                       "body_bytes INTEGER DEFAULT 0,"
                       "status TEXT NOT NULL,"
                       "msg_id TEXT,"
                       "error TEXT,"
                       "updated_at TEXT,"
                       "FOREIGN KEY(file_id) REFERENCES post_files(id) ON DELETE CASCADE,"
                       "PRIMARY KEY(file_id, part)) WITHOUT ROWID"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS post_article_attempts ("
                       "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                       "file_id INTEGER NOT NULL,"
                       "part INTEGER NOT NULL,"
                       "attempt_no INTEGER NOT NULL,"
                       "msg_id TEXT,"
                       "status TEXT NOT NULL,"
                       "error TEXT,"
                       "created_at TEXT NOT NULL,"
                       "finished_at TEXT,"
                       "FOREIGN KEY(file_id) REFERENCES post_files(id) ON DELETE CASCADE)"),
    };
}

//! Their indexes, and what v2 added (post_info, post_meta).
QStringList postIndexesAndFacts()
{
    return { QStringLiteral("CREATE INDEX IF NOT EXISTS idx_posts_status ON posts(status)"),
             QStringLiteral(
                 "CREATE INDEX IF NOT EXISTS idx_articles_status ON post_articles(status)"),
             QStringLiteral("CREATE INDEX IF NOT EXISTS idx_groups_post ON post_groups(post_id)"),
             QStringLiteral("CREATE INDEX IF NOT EXISTS idx_files_post ON post_files(post_id)"),
             // Without this index the per-article status UPDATEs (posted/failed/unknown,
             // keyed on file_id+part) full-scan post_article_attempts, a table that grows
             // for the whole queue and is never pruned for successful posts. That turns
             // finalization flushing into O(N^2) work and makes the inter-post stall grow
             // post after post. (file_id, part) also covers the resume-purge delete.
             QStringLiteral("CREATE INDEX IF NOT EXISTS idx_attempts_file_part "
                            "ON post_article_attempts(file_id, part)"),
             // Facts about a post that the aggregates of `posts` cannot express.
             // post_size_bytes is NOT a duplicate of posts.size_bytes: the latter
             // sums everything that was posted, this one is the archive and its
             // parity only, without the .nfo copied next to the rar volumes.
             QStringLiteral("CREATE TABLE IF NOT EXISTS post_info ("
                            "post_id INTEGER PRIMARY KEY,"
                            "par2_pct INTEGER,"
                            "post_size_bytes INTEGER,"
                            "active_seconds INTEGER,"
                            "article_size_bytes INTEGER,"
                            "source_path TEXT,"
                            "original_name TEXT,"
                            "app_version TEXT,"
                            "FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE CASCADE)"),
             // User metadata. The scope decides whether it may leave the machine:
             // 'local' stays in the post info file, 'nzb' is also published in the
             // <head> of the nzb, which circulates.
             QStringLiteral("CREATE TABLE IF NOT EXISTS post_meta ("
                            "post_id INTEGER NOT NULL,"
                            "key TEXT NOT NULL,"
                            "value TEXT,"
                            "scope TEXT NOT NULL DEFAULT 'local' CHECK(scope IN ('local','nzb')),"
                            "PRIMARY KEY(post_id, key),"
                            "FOREIGN KEY(post_id) REFERENCES posts(id) ON DELETE CASCADE)") };
}

} // namespace

//! The tables of the first schemas, created on a new database; later ones
//! come with their migration.
const QStringList &PostHistoryStore::_baseStatements()
{
    static const QStringList statements = postTables() + postIndexesAndFacts();
    return statements;
}

//! A history this version may migrate: created and brought to kSchemaVersion,
//! inside the transaction opened by _execSchema().
bool PostHistoryStore::_createAndMigrate(QSqlDatabase &db, QString *error)
{
    for (const QString &sql : _baseStatements()) {
        QSqlQuery q(db);
        if (!q.exec(sql)) {
            setError(error, q);
            return false;
        }
    }
    return _migrateSchema(db, error);
}

//! Reads the stored schema version, refuses a database written by a newer
//! ngPost, applies the pending migrations, then records the new version. Runs
//! inside the transaction opened by _execSchema().
//!
//! Until now the version row was rewritten to '1' on every open and never read
//! back, which meant there was no migration story at all.
bool PostHistoryStore::_migrateSchema(QSqlDatabase &db, QString *error)
{
    int storedVersion = 0;
    bool hasStoredVersion = false;
    {
        QSqlQuery q(db);
        q.prepare(QStringLiteral("SELECT value FROM schema_meta WHERE key='version'"));
        if (!q.exec()) {
            setError(error, q);
            return false;
        }
        if (q.next()) {
            hasStoredVersion = true;
            bool ok = false;
            storedVersion = q.value(0).toString().toInt(&ok);
            if (!ok || storedVersion <= 0) {
                if (error)
                    *error = QStringLiteral("invalid history schema version '%1'")
                                 .arg(q.value(0).toString());
                return false;
            }
        }
    }

    if (!hasStoredVersion) {
        // No version yet: either a brand new database, or one from before the
        // version row was read back. Both have the v1 shape at this point,
        // since the CREATE TABLE statements above just ran.
        storedVersion = 1;
    }

    if (storedVersion > kSchemaVersion) {
        if (error)
            *error = QStringLiteral(
                         "this history database was written by a newer ngPost "
                         "(schema v%1, this version understands v%2); "
                         "update ngPost rather than risking your history")
                         .arg(storedVersion)
                         .arg(kSchemaVersion);
        return false;
    }

    // v1 -> v2 adds post_info and post_meta, both created above by
    // CREATE TABLE IF NOT EXISTS, which does apply to an existing database
    // (unlike a new column, which would need an ALTER TABLE).

    // v2 -> v3 records the exact part boundary. CREATE TABLE above already
    // gives brand-new and v1 databases the current shape; an existing v2 table
    // needs the column added explicitly.
    bool hasArticleSizeColumn = false;
    {
        QSqlQuery q(db);
        if (!q.exec(QStringLiteral("PRAGMA table_info(post_info)"))) {
            setError(error, q);
            return false;
        }
        while (q.next()) {
            if (q.value(1).toString() == QStringLiteral("article_size_bytes")) {
                hasArticleSizeColumn = true;
                break;
            }
        }
    }
    if (!hasArticleSizeColumn) {
        QSqlQuery q(db);
        if (!q.exec(QStringLiteral(
                "ALTER TABLE post_info ADD COLUMN article_size_bytes INTEGER"))) {
            setError(error, q);
            return false;
        }
    }

    // v3 -> v4 records the size of the article as posted (yEnc encoded), which
    // is what an nzb <segment bytes> must advertise. `bytes` keeps meaning the
    // slice of the source file, because resolveArticleSizeBytes() reconstructs
    // the configured article size from it. Rows written before this migration
    // keep body_bytes = 0 and fall back to `bytes`, as they always did.
    bool hasArticleBodyBytesColumn = false;
    {
        QSqlQuery q(db);
        if (!q.exec(QStringLiteral("PRAGMA table_info(post_articles)"))) {
            setError(error, q);
            return false;
        }
        while (q.next()) {
            if (q.value(1).toString() == QStringLiteral("body_bytes")) {
                hasArticleBodyBytesColumn = true;
                break;
            }
        }
    }
    if (!hasArticleBodyBytesColumn) {
        QSqlQuery q(db);
        if (!q.exec(QStringLiteral(
                "ALTER TABLE post_articles ADD COLUMN body_bytes INTEGER DEFAULT 0"))) {
            setError(error, q);
            return false;
        }
    }

    // v4 -> v5 turns post_articles WITHOUT ROWID, for the reason spelled out
    // next to its CREATE TABLE. SQLite cannot convert a table in place, so
    // this is the rebuild its documentation prescribes: create, copy, drop,
    // rename, recreate the index. It rides the transaction _execSchema()
    // opened around us, so it commits whole or not at all, and a database
    // already in that shape is skipped -- which is what makes an interrupted
    // upgrade safe to re-enter.
    bool articlesAreWithoutRowId = false;
    {
        QSqlQuery q(db);
        if (!q.exec(QStringLiteral("SELECT sql FROM sqlite_master "
                                   "WHERE type='table' AND name='post_articles'"))) {
            setError(error, q);
            return false;
        }
        if (q.next())
            articlesAreWithoutRowId = q.value(0).toString().contains(
                    QStringLiteral("WITHOUT ROWID"), Qt::CaseInsensitive);
    }
    if (!articlesAreWithoutRowId) {
        static QStringList const rebuild = {
            QStringLiteral("CREATE TABLE post_articles_v5 ("
                           "file_id INTEGER NOT NULL,"
                           "part INTEGER NOT NULL,"
                           "pos INTEGER DEFAULT 0,"
                           "bytes INTEGER DEFAULT 0,"
                           "body_bytes INTEGER DEFAULT 0,"
                           "status TEXT NOT NULL,"
                           "msg_id TEXT,"
                           "error TEXT,"
                           "updated_at TEXT,"
                           "FOREIGN KEY(file_id) REFERENCES post_files(id) ON DELETE CASCADE,"
                           "PRIMARY KEY(file_id, part)) WITHOUT ROWID"),
            // The EXISTS clause is not a filter on real data: an article row
            // whose file is gone is one the foreign key says cannot exist and
            // that nothing can read, and ON DELETE CASCADE would have taken
            // it. Copying it would fail the constraint and abort the whole
            // upgrade, which is a far worse outcome than leaving it behind.
            QStringLiteral("INSERT INTO post_articles_v5(file_id, part, pos, bytes,"
                           "body_bytes, status, msg_id, error, updated_at) "
                           "SELECT a.file_id, a.part, a.pos, a.bytes, a.body_bytes, a.status,"
                           "a.msg_id, a.error, a.updated_at FROM post_articles a "
                           "WHERE EXISTS (SELECT 1 FROM post_files f WHERE f.id = a.file_id)"),
            QStringLiteral("DROP TABLE post_articles"),
            QStringLiteral("ALTER TABLE post_articles_v5 RENAME TO post_articles"),
            QStringLiteral("CREATE INDEX IF NOT EXISTS idx_articles_status "
                           "ON post_articles(status)"),
        };

        for (QString const &step : rebuild) {
            QSqlQuery q(db);
            if (!q.exec(step)) {
                setError(error, q);
                return false;
            }
        }
    }

    if (!_migrateToV6(db, error))
        return false;

    if (storedVersion < kSchemaVersion) { // raised, never lowered
        QSqlQuery q(db);
        q.prepare(QStringLiteral("INSERT OR REPLACE INTO schema_meta(key, value) "
                                 "VALUES('version', ?)"));
        q.addBindValue(QString::number(kSchemaVersion));
        if (!q.exec()) {
            setError(error, q);
            return false;
        }
    }
    return true;
}

qint64 PostHistoryStore::createPost(const PostRecord &record, QString *error)
{
    // This overload predates post_info. Keeping it genuinely legacy matters to
    // CSV imports: empty values are unknown facts, not a complete modern row.
    return _createPost(record, nullptr, QMap<QString, MetaValue>(), error);
}

qint64 PostHistoryStore::createPost(const PostRecord &record,
                                    const PostInfo &info,
                                    const QMap<QString, MetaValue> &meta,
                                    QString *error)
{
    return _createPost(record, &info, meta, error);
}

qint64 PostHistoryStore::_createPost(const PostRecord &record,
                                     const PostInfo *info,
                                     const QMap<QString, MetaValue> &meta,
                                     QString *error)
{
    if (!initialize(error))
        return 0;

    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        setError(error, db);
        return 0;
    }

    QSqlQuery q(db);
    // started_at is left NULL on purpose: a job can wait a long time in the
    // queue, and it is markPostStarted() that records when the transfer really
    // began.
    q.prepare(QStringLiteral("INSERT INTO posts("
                             "created_at, nzb_name, nzb_path, status,"
                             "rar_name, rar_pass, has_password, password_stored,"
                             "password_origin, from_addr, do_compress, do_par2,"
                             "obfuscate_articles, obfuscate_file_name, resume_state)"
                             "VALUES(?, ?, ?, 'posting', ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'resumable')"));
    const bool passwordStored = _storePasswords && !record.rarPass.isEmpty();
    q.addBindValue(nowIso());
    q.addBindValue(record.nzbName);
    q.addBindValue(record.nzbPath);
    q.addBindValue(record.rarName);
    q.addBindValue(passwordStored ? record.rarPass : QString());
    q.addBindValue(record.hasPassword ? 1 : 0);
    q.addBindValue(passwordStored ? 1 : 0);
    q.addBindValue(record.passwordOrigin);
    q.addBindValue(record.from);
    q.addBindValue(record.doCompress ? 1 : 0);
    q.addBindValue(record.doPar2 ? 1 : 0);
    q.addBindValue(record.obfuscateArticles ? 1 : 0);
    q.addBindValue(record.obfuscateFileName ? 1 : 0);
    if (!q.exec()) {
        setError(error, q);
        db.rollback();
        return 0;
    }
    const qint64 postId = q.lastInsertId().toLongLong();

    for (const QString &group : record.groups) {
        QSqlQuery g(db);
        g.prepare(QStringLiteral("INSERT INTO post_groups(post_id, group_name) VALUES(?, ?)"));
        g.addBindValue(postId);
        g.addBindValue(group);
        if (!g.exec()) {
            setError(error, g);
            db.rollback();
            return 0;
        }
    }

    if ((info && !_writePostInfo(db, postId, *info, error))
        || !_writePostMeta(db, postId, meta, error)) {
        db.rollback();
        return 0;
    }

    if (!db.commit()) {
        setError(error, db);
        return 0;
    }
    return postId;
}

bool PostHistoryStore::_writePostInfo(QSqlDatabase &db,
                                      qint64 postId,
                                      const PostInfo &info,
                                      QString *error)
{
    QSqlQuery q(db);
    q.prepare(QStringLiteral("INSERT INTO post_info("
                             "post_id, par2_pct, post_size_bytes, active_seconds,"
                             "article_size_bytes, source_path, original_name, app_version)"
                             "VALUES(?, ?, ?, ?, ?, ?, ?, ?)"
                             "ON CONFLICT(post_id) DO UPDATE SET"
                             " par2_pct=excluded.par2_pct,"
                             " article_size_bytes=excluded.article_size_bytes,"
                             " source_path=excluded.source_path,"
                             " original_name=excluded.original_name,"
                             " app_version=excluded.app_version"));
    q.addBindValue(postId);
    q.addBindValue(info.par2Pct < 0 ? QVariant() : QVariant(info.par2Pct));
    q.addBindValue(info.postSizeBytes < 0 ? QVariant() : QVariant(info.postSizeBytes));
    q.addBindValue(info.activeSeconds < 0 ? QVariant() : QVariant(info.activeSeconds));
    q.addBindValue(info.articleSizeBytes <= 0 ? QVariant() : QVariant(info.articleSizeBytes));
    q.addBindValue(info.sourcePath);
    q.addBindValue(info.originalName);
    q.addBindValue(info.appVersion);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::_writePostMeta(QSqlDatabase &db,
                                      qint64 postId,
                                      const QMap<QString, MetaValue> &meta,
                                      QString *error)
{
    for (auto it = meta.cbegin(); it != meta.cend(); ++it) {
        const QString key = it.key().trimmed();
        if (key.isEmpty())
            continue;
        // "password" is a secret, stored and purged like the archive password;
        // letting it in here would bypass HISTORY_STORE_PASSWORDS, survive
        // purgePassword() and come back out despite includePassword=false.
        if (key.compare(QStringLiteral("password"), Qt::CaseInsensitive) == 0)
            continue;

        QSqlQuery q(db);
        q.prepare(QStringLiteral("INSERT INTO post_meta(post_id, key, value, scope)"
                                 "VALUES(?, ?, ?, ?)"
                                 "ON CONFLICT(post_id, key) DO UPDATE SET"
                                 " value=excluded.value, scope=excluded.scope"));
        q.addBindValue(postId);
        q.addBindValue(key);
        q.addBindValue(it.value().value);
        q.addBindValue(it.value().scope == MetaScope::Nzb ? QStringLiteral("nzb")
                                                          : QStringLiteral("local"));
        if (!q.exec()) {
            setError(error, q);
            return false;
        }
    }
    return true;
}

bool PostHistoryStore::setPostMeta(qint64 postId,
                                   const QMap<QString, MetaValue> &meta,
                                   QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        setError(error, db);
        return false;
    }
    if (!_writePostMeta(db, postId, meta, error)) {
        db.rollback();
        return false;
    }
    if (!db.commit()) {
        setError(error, db);
        return false;
    }
    return true;
}

bool PostHistoryStore::markPostStarted(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);

    QSqlQuery q(db);
    // "COALESCE": a resume keeps the date of the first attempt. A post admitted
    // by the queue manager leaves 'queued' only now, when it really starts.
    q.prepare(QStringLiteral("UPDATE posts SET started_at=COALESCE(started_at, ?),"
                             "status=CASE WHEN status='queued' THEN 'posting' ELSE status END "
                             "WHERE id=?"));
    q.addBindValue(nowIso());
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::updatePostNzbPath(qint64 postId, const QString &nzbPath, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE posts SET nzb_path=?, nzb_name=? WHERE id=?"));
    q.addBindValue(nzbPath);
    q.addBindValue(QFileInfo(nzbPath).fileName());
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::setPostSizeIfUnset(qint64 postId, qint64 sizeBytes, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    // Only the first attempt knows the size of the whole post; a resume only
    // ever sees the leftovers.
    q.prepare(QStringLiteral("UPDATE post_info SET post_size_bytes=? "
                             "WHERE post_id=? AND post_size_bytes IS NULL"));
    q.addBindValue(sizeBytes);
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::addActiveSeconds(qint64 postId, qint64 seconds, QString *error)
{
    if (!initialize(error))
        return false;
    if (seconds <= 0)
        return true;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE post_info SET active_seconds=COALESCE(active_seconds, 0) + ? "
                             "WHERE post_id=?"));
    q.addBindValue(seconds);
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::finalizePost(qint64 postId,
                                   const QString &status,
                                   const QString &avgSpeed,
                                   qint64 activeSeconds,
                                   QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        setError(error, db);
        return false;
    }
    // updatePostStatus() recomputes its counters from post_files/post_articles,
    // so the sizes and counts it is given are ignored on purpose.
    if (!updatePostStatus(postId, status, 0, 0, 0, 0, avgSpeed, error)
        || !addActiveSeconds(postId, activeSeconds, error)) {
        db.rollback();
        return false;
    }
    if (!db.commit()) {
        setError(error, db);
        return false;
    }
    return true;
}

bool PostHistoryStore::updatePostStatus(qint64 postId,
                                        const QString &status,
                                        int nbFiles,
                                        int nbArticles,
                                        int nbFailedArticles,
                                        qint64 sizeBytes,
                                        const QString &avgSpeed,
                                        QString *error)
{
    Q_UNUSED(nbFiles)
    Q_UNUSED(nbArticles)
    Q_UNUSED(nbFailedArticles)
    Q_UNUSED(sizeBytes)

    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    bool hasFiles = false;
    {
        QSqlQuery resumable(db);
        resumable.prepare(QStringLiteral("SELECT EXISTS(SELECT 1 FROM post_files WHERE post_id=?)"));
        resumable.addBindValue(postId);
        if (!resumable.exec() || !resumable.next()) {
            setError(error, resumable);
            return false;
        }
        hasFiles = resumable.value(0).toBool();
    }
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE posts SET status=?, finished_at=?,"
                             "nb_files=(SELECT COUNT(*) FROM post_files WHERE post_id=?),"
                             "nb_articles=(SELECT COALESCE(SUM(total_articles), 0) "
                             "FROM post_files WHERE post_id=?),"
                             "nb_failed_articles=(SELECT COUNT(*) FROM post_articles "
                             "WHERE file_id IN (SELECT id FROM post_files WHERE post_id=?) "
                             "AND status IN ('failed','unknown')),"
                             "size_bytes=(SELECT COALESCE(SUM(size_bytes), 0) "
                             "FROM post_files WHERE post_id=?),"
                             "avg_speed=?, resume_state=?, resume_reason=? WHERE id=?"));
    q.addBindValue(status);
    q.addBindValue(nowIso());
    q.addBindValue(postId);
    q.addBindValue(postId);
    q.addBindValue(postId);
    q.addBindValue(postId);
    q.addBindValue(avgSpeed);
    const bool canResume = status != QStringLiteral("success") && hasFiles;
    q.addBindValue(canResume ? QStringLiteral("resumable") : QString());
    q.addBindValue(status == QStringLiteral("success")
                       ? QString()
                       : (canResume ? QStringLiteral("failed or unknown articles remain")
                                    : QStringLiteral("posting never started; nothing to resume")));
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }

    // Once a post reaches a terminal status, its per-attempt audit rows are dead
    // weight: nothing reads post_article_attempts (NZB regeneration and resume
    // both rely on post_articles), and keeping them lets the table grow unbounded
    // across a posting queue. Drop them here, best-effort: the status update is
    // the critical part and must not fail because of this housekeeping, so a purge
    // error is not propagated (the rows stay and get collected on a later pass).
    if (status == QStringLiteral("success") || status == QStringLiteral("partial")
        || status == QStringLiteral("failed")) {
        QSqlQuery purge(db);
        purge.prepare(QStringLiteral("DELETE FROM post_article_attempts "
                                     "WHERE file_id IN (SELECT id FROM post_files WHERE post_id=?)"));
        purge.addBindValue(postId);
        purge.exec();
    }
    return true;
}

bool PostHistoryStore::markPostResuming(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    // Keep the previous terminal facts until this attempt itself completes.
    // In particular, a resume refused before transfer must be able to restore
    // the row without inventing a new finish time or losing its average speed.
    q.prepare(QStringLiteral("UPDATE posts SET status='posting',"
                             "resume_state='resumable', resume_reason='resume in progress' "
                             "WHERE id=?"));
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::setPostAbandoned(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE posts SET status='cancelled', resume_state=NULL,"
                             "resume_reason='abandoned by user' WHERE id=?"));
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::purgeResumeData(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        setError(error, db);
        return false;
    }
    QSqlQuery delAttempts(db);
    delAttempts.prepare(QStringLiteral("DELETE FROM post_article_attempts "
                                       "WHERE file_id IN (SELECT id FROM post_files WHERE post_id=?)"));
    delAttempts.addBindValue(postId);
    if (!delAttempts.exec()) {
        setError(error, delAttempts);
        db.rollback();
        return false;
    }
    QSqlQuery upd(db);
    upd.prepare(QStringLiteral("UPDATE posts SET resume_state=NULL,"
                               "resume_reason='resume data purged' WHERE id=?"));
    upd.addBindValue(postId);
    if (!upd.exec()) {
        setError(error, upd);
        db.rollback();
        return false;
    }
    if (!db.commit()) {
        setError(error, db);
        return false;
    }
    return true;
}

bool PostHistoryStore::purgePassword(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE posts SET rar_pass='', password_stored=0 WHERE id=?"));
    q.addBindValue(postId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

qint64 PostHistoryStore::upsertFile(const FileRecord &record, QString *error)
{
    if (!initialize(error))
        return 0;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path,"
                             "posted_name, size_bytes, mtime_epoch, total_articles,"
                             "groups_text, status) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)"
                             "ON CONFLICT(post_id, ordinal) DO UPDATE SET "
                             "original_path=excluded.original_path,"
                             "posted_name=excluded.posted_name,"
                             "size_bytes=excluded.size_bytes,"
                             "mtime_epoch=excluded.mtime_epoch,"
                             "total_articles=excluded.total_articles,"
                             "groups_text=excluded.groups_text,"
                             "status=excluded.status"));
    q.addBindValue(record.postId);
    q.addBindValue(record.ordinal);
    q.addBindValue(record.originalPath);
    q.addBindValue(record.postedName);
    q.addBindValue(record.sizeBytes);
    q.addBindValue(record.mtimeEpoch);
    q.addBindValue(record.totalArticles);
    q.addBindValue(joinGroups(record.groups));
    q.addBindValue(record.status);
    if (!q.exec()) {
        setError(error, q);
        return 0;
    }

    QSqlQuery s(db);
    s.prepare(QStringLiteral("SELECT id FROM post_files WHERE post_id=? AND ordinal=?"));
    s.addBindValue(record.postId);
    s.addBindValue(record.ordinal);
    if (!s.exec() || !s.next()) {
        setError(error, s);
        return 0;
    }
    return s.value(0).toLongLong();
}

bool PostHistoryStore::updateFileStatus(qint64 fileId, const QString &status, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE post_files SET status=? WHERE id=?"));
    q.addBindValue(status);
    q.addBindValue(fileId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::upsertArticle(const ArticleRecord &record, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                             "status, msg_id, error, updated_at)"
                             "VALUES(?, ?, ?, ?, ?, ?, ?, ?)"
                             "ON CONFLICT(file_id, part) DO UPDATE SET "
                             "pos=excluded.pos, bytes=excluded.bytes,"
                             "status=excluded.status, msg_id=excluded.msg_id,"
                             "error=excluded.error, updated_at=excluded.updated_at"));
    q.addBindValue(record.fileId);
    q.addBindValue(record.part);
    q.addBindValue(record.pos);
    q.addBindValue(record.bytes);
    q.addBindValue(record.status);
    q.addBindValue(record.msgId);
    q.addBindValue(record.error);
    q.addBindValue(nowIso());
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::updateArticlePayload(qint64 fileId,
                                            int part,
                                            qint64 pos,
                                            qint64 bytes,
                                            QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    q.prepare(QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                             "status, updated_at)"
                             "VALUES(?, ?, ?, ?, 'pending', ?)"
                             "ON CONFLICT(file_id, part) DO UPDATE SET "
                             "pos=excluded.pos, bytes=excluded.bytes,"
                             "updated_at=excluded.updated_at"));
    q.addBindValue(fileId);
    q.addBindValue(part);
    q.addBindValue(pos);
    q.addBindValue(bytes);
    q.addBindValue(nowIso());
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::markArticlePosting(qint64 fileId,
                                          int part,
                                          const QString &msgId,
                                          int attemptNo,
                                          QString *error)
{
    return markArticlePosting(fileId, part, msgId, attemptNo, -1, -1, error);
}

bool PostHistoryStore::markArticlePosting(qint64 fileId,
                                          int part,
                                          const QString &msgId,
                                          int attemptNo,
                                          qint64 pos,
                                          qint64 bytes,
                                          QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        setError(error, db);
        return false;
    }
    QSqlQuery a(db);
    a.prepare(QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                             "status, msg_id, error, updated_at)"
                             "VALUES(?, ?, ?, ?, 'posting', ?, '', ?)"
                             "ON CONFLICT(file_id, part) DO UPDATE SET "
                             "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                             "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                             "status='posting', msg_id=excluded.msg_id,"
                             "updated_at=excluded.updated_at"));
    a.addBindValue(fileId);
    a.addBindValue(part);
    a.addBindValue(storedPayloadPos(pos, bytes));
    a.addBindValue(storedPayloadBytes(bytes));
    a.addBindValue(msgId);
    a.addBindValue(nowIso());
    if (!a.exec()) {
        setError(error, a);
        db.rollback();
        return false;
    }
    QSqlQuery t(db);
    t.prepare(QStringLiteral("INSERT INTO post_article_attempts(file_id, part,"
                             "attempt_no, msg_id, status, created_at)"
                             "VALUES(?, ?, ?, ?, 'posting', ?)"));
    t.addBindValue(fileId);
    t.addBindValue(part);
    t.addBindValue(attemptNo);
    t.addBindValue(msgId);
    t.addBindValue(nowIso());
    if (!t.exec()) {
        setError(error, t);
        db.rollback();
        return false;
    }
    if (!db.commit()) {
        setError(error, db);
        return false;
    }
    return true;
}

bool PostHistoryStore::markArticlePosted(qint64 fileId, int part, const QString &msgId, QString *error)
{
    return markArticlePosted(fileId, part, msgId, -1, -1, error);
}

bool PostHistoryStore::markArticlePosted(qint64 fileId,
                                         int part,
                                         const QString &msgId,
                                         qint64 pos,
                                         qint64 bytes,
                                         QString *error)
{
    // Same guard as every other entry point: never touch dbFor() before the
    // schema exists, or the database file gets created empty and every query
    // against it fails.
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery a(db);
    a.prepare(QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                             "status, msg_id, error, updated_at)"
                             "VALUES(?, ?, ?, ?, 'posted', ?, '', ?)"
                             "ON CONFLICT(file_id, part) DO UPDATE SET "
                             "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                             "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                             "status='posted', msg_id=excluded.msg_id, error='',"
                             "updated_at=excluded.updated_at"));
    a.addBindValue(fileId);
    a.addBindValue(part);
    a.addBindValue(storedPayloadPos(pos, bytes));
    a.addBindValue(storedPayloadBytes(bytes));
    a.addBindValue(msgId);
    a.addBindValue(nowIso());
    if (!a.exec()) {
        setError(error, a);
        return false;
    }
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE post_article_attempts SET status='posted',"
                             "finished_at=? WHERE file_id=? AND part=? AND msg_id=?"
                             " AND status='posting'"));
    q.addBindValue(nowIso());
    q.addBindValue(fileId);
    q.addBindValue(part);
    q.addBindValue(msgId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::markArticleFailed(qint64 fileId,
                                         int part,
                                         const QString &msgId,
                                         const QString &err,
                                         QString *error)
{
    return markArticleFailed(fileId, part, msgId, err, -1, -1, error);
}

bool PostHistoryStore::markArticleFailed(qint64 fileId,
                                         int part,
                                         const QString &msgId,
                                         const QString &err,
                                         qint64 pos,
                                         qint64 bytes,
                                         QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery a(db);
    a.prepare(QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                             "status, msg_id, error, updated_at)"
                             "VALUES(?, ?, ?, ?, 'failed', ?, ?, ?)"
                             "ON CONFLICT(file_id, part) DO UPDATE SET "
                             "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                             "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                             "status='failed', msg_id=excluded.msg_id, error=excluded.error,"
                             "updated_at=excluded.updated_at"));
    a.addBindValue(fileId);
    a.addBindValue(part);
    a.addBindValue(storedPayloadPos(pos, bytes));
    a.addBindValue(storedPayloadBytes(bytes));
    a.addBindValue(msgId);
    a.addBindValue(err);
    a.addBindValue(nowIso());
    if (!a.exec()) {
        setError(error, a);
        return false;
    }
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE post_article_attempts SET status='failed',"
                             "error=?, finished_at=? WHERE file_id=? AND part=?"
                             " AND msg_id=? AND status='posting'"));
    q.addBindValue(err);
    q.addBindValue(nowIso());
    q.addBindValue(fileId);
    q.addBindValue(part);
    q.addBindValue(msgId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::markArticleUnknown(qint64 fileId,
                                          int part,
                                          const QString &msgId,
                                          const QString &err,
                                          QString *error)
{
    return markArticleUnknown(fileId, part, msgId, err, -1, -1, error);
}

bool PostHistoryStore::markArticleUnknown(qint64 fileId,
                                          int part,
                                          const QString &msgId,
                                          const QString &err,
                                          qint64 pos,
                                          qint64 bytes,
                                          QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery a(db);
    a.prepare(
        QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                       "status, msg_id, error, updated_at)"
                       "VALUES(?, ?, ?, ?, 'unknown', ?, ?, ?)"
                       "ON CONFLICT(file_id, part) DO UPDATE SET "
                       "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                       "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                       "status='unknown', msg_id=excluded.msg_id, error=excluded.error,"
                       "updated_at=excluded.updated_at "
                       "WHERE post_articles.status!='posted'"));
    a.addBindValue(fileId);
    a.addBindValue(part);
    a.addBindValue(storedPayloadPos(pos, bytes));
    a.addBindValue(storedPayloadBytes(bytes));
    a.addBindValue(msgId);
    a.addBindValue(err);
    a.addBindValue(nowIso());
    if (!a.exec()) {
        setError(error, a);
        return false;
    }
    QSqlQuery q(db);
    q.prepare(QStringLiteral("UPDATE post_article_attempts SET status='unknown',"
                             "error=?, finished_at=? WHERE file_id=? AND part=?"
                             " AND msg_id=? AND status='posting'"));
    q.addBindValue(err);
    q.addBindValue(nowIso());
    q.addBindValue(fileId);
    q.addBindValue(part);
    q.addBindValue(msgId);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }
    return true;
}

bool PostHistoryStore::applyArticleEvents(const QList<ArticleEvent> &events, QString *error)
{
    if (events.isEmpty())
        return true;
    if (!initialize(error))
        return false;

    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        setError(error, db);
        return false;
    }

    QSqlQuery postingArticle(db);
    QSqlQuery postingAttempt(db);
    QSqlQuery postedArticle(db);
    QSqlQuery postedAttempt(db);
    QSqlQuery failedArticle(db);
    QSqlQuery failedAttempt(db);
    QSqlQuery unknownArticle(db);
    QSqlQuery unknownAttempt(db);

    auto prepare = [&](QSqlQuery &q, const QString &sql) {
        if (q.prepare(sql))
            return true;
        setError(error, q);
        db.rollback();
        return false;
    };

    if (!prepare(postingArticle,
                 QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                                "status, msg_id, error, updated_at, body_bytes)"
                                "VALUES(?, ?, ?, ?, 'posting', ?, '', ?, ?)"
                                "ON CONFLICT(file_id, part) DO UPDATE SET "
                                "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                                "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                                "body_bytes=CASE WHEN excluded.body_bytes > 0"
                                " THEN excluded.body_bytes ELSE body_bytes END,"
                                "status='posting', msg_id=excluded.msg_id,"
                                "updated_at=excluded.updated_at "
                                "WHERE post_articles.status!='posted'"))
        || !prepare(postingAttempt,
                    QStringLiteral("INSERT INTO post_article_attempts(file_id, part,"
                                   "attempt_no, msg_id, status, created_at)"
                                   "VALUES(?, ?, ?, ?, 'posting', ?)"))
        || !prepare(postedArticle,
                    QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                                   "status, msg_id, error, updated_at, body_bytes)"
                                   "VALUES(?, ?, ?, ?, 'posted', ?, '', ?, ?)"
                                   "ON CONFLICT(file_id, part) DO UPDATE SET "
                                   "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                                   "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                                   "body_bytes=CASE WHEN excluded.body_bytes > 0"
                                   " THEN excluded.body_bytes ELSE body_bytes END,"
                                   "status='posted', msg_id=excluded.msg_id, error='',"
                                   "updated_at=excluded.updated_at"))
        || !prepare(postedAttempt,
                    QStringLiteral("UPDATE post_article_attempts SET status='posted',"
                                   "finished_at=? WHERE file_id=? AND part=? AND msg_id=?"
                                   " AND status='posting'"))
        || !prepare(failedArticle,
                    QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                                   "status, msg_id, error, updated_at, body_bytes)"
                                   "VALUES(?, ?, ?, ?, 'failed', ?, ?, ?, ?)"
                                   "ON CONFLICT(file_id, part) DO UPDATE SET "
                                   "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                                   "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                                   "body_bytes=CASE WHEN excluded.body_bytes > 0"
                                   " THEN excluded.body_bytes ELSE body_bytes END,"
                                   "status='failed', msg_id=excluded.msg_id, error=excluded.error,"
                                   "updated_at=excluded.updated_at "
                                   "WHERE post_articles.status!='posted'"))
        || !prepare(failedAttempt,
                    QStringLiteral("UPDATE post_article_attempts SET status='failed',"
                                   "error=?, finished_at=? WHERE file_id=? AND part=?"
                                   " AND msg_id=? AND status='posting'"))
        || !prepare(unknownArticle,
                    QStringLiteral("INSERT INTO post_articles(file_id, part, pos, bytes,"
                                   "status, msg_id, error, updated_at, body_bytes)"
                                   "VALUES(?, ?, ?, ?, 'unknown', ?, ?, ?, ?)"
                                   "ON CONFLICT(file_id, part) DO UPDATE SET "
                                   "pos=CASE WHEN excluded.bytes > 0 THEN excluded.pos ELSE pos END,"
                                   "bytes=CASE WHEN excluded.bytes > 0 THEN excluded.bytes ELSE bytes END,"
                                   "body_bytes=CASE WHEN excluded.body_bytes > 0"
                                   " THEN excluded.body_bytes ELSE body_bytes END,"
                                   "status='unknown', msg_id=excluded.msg_id, error=excluded.error,"
                                   "updated_at=excluded.updated_at "
                                   "WHERE post_articles.status!='posted'"))
        || !prepare(unknownAttempt,
                    QStringLiteral("UPDATE post_article_attempts SET status='unknown',"
                                   "error=?, finished_at=? WHERE file_id=? AND part=?"
                                   " AND msg_id=? AND status='posting'"))) {
        return false;
    }

    auto execPrepared = [&](QSqlQuery &q) {
        if (q.exec())
            return true;
        setError(error, q);
        db.rollback();
        return false;
    };

    for (const ArticleEvent &event : events) {
        if (!event.fileId || event.part <= 0)
            continue;

        const QString stamp = nowIso();
        switch (event.kind) {
        case ArticleEvent::Kind::Posting:
            postingArticle.bindValue(0, event.fileId);
            postingArticle.bindValue(1, event.part);
            postingArticle.bindValue(2, storedPayloadPos(event.pos, event.bytes));
            postingArticle.bindValue(3, storedPayloadBytes(event.bytes));
            postingArticle.bindValue(4, event.msgId);
            postingArticle.bindValue(5, stamp);
            postingArticle.bindValue(6, storedPayloadBytes(event.bodyBytes));
            if (!execPrepared(postingArticle))
                return false;

            postingAttempt.bindValue(0, event.fileId);
            postingAttempt.bindValue(1, event.part);
            postingAttempt.bindValue(2, event.attemptNo);
            postingAttempt.bindValue(3, event.msgId);
            postingAttempt.bindValue(4, stamp);
            if (!execPrepared(postingAttempt))
                return false;
            break;

        case ArticleEvent::Kind::Posted:
            postedArticle.bindValue(0, event.fileId);
            postedArticle.bindValue(1, event.part);
            postedArticle.bindValue(2, storedPayloadPos(event.pos, event.bytes));
            postedArticle.bindValue(3, storedPayloadBytes(event.bytes));
            postedArticle.bindValue(4, event.msgId);
            postedArticle.bindValue(5, stamp);
            postedArticle.bindValue(6, storedPayloadBytes(event.bodyBytes));
            if (!execPrepared(postedArticle))
                return false;

            postedAttempt.bindValue(0, stamp);
            postedAttempt.bindValue(1, event.fileId);
            postedAttempt.bindValue(2, event.part);
            postedAttempt.bindValue(3, event.msgId);
            if (!execPrepared(postedAttempt))
                return false;
            break;

        case ArticleEvent::Kind::Failed:
            failedArticle.bindValue(0, event.fileId);
            failedArticle.bindValue(1, event.part);
            failedArticle.bindValue(2, storedPayloadPos(event.pos, event.bytes));
            failedArticle.bindValue(3, storedPayloadBytes(event.bytes));
            failedArticle.bindValue(4, event.msgId);
            failedArticle.bindValue(5, event.error);
            failedArticle.bindValue(6, stamp);
            failedArticle.bindValue(7, storedPayloadBytes(event.bodyBytes));
            if (!execPrepared(failedArticle))
                return false;

            failedAttempt.bindValue(0, event.error);
            failedAttempt.bindValue(1, stamp);
            failedAttempt.bindValue(2, event.fileId);
            failedAttempt.bindValue(3, event.part);
            failedAttempt.bindValue(4, event.msgId);
            if (!execPrepared(failedAttempt))
                return false;
            break;

        case ArticleEvent::Kind::Unknown:
            unknownArticle.bindValue(0, event.fileId);
            unknownArticle.bindValue(1, event.part);
            unknownArticle.bindValue(2, storedPayloadPos(event.pos, event.bytes));
            unknownArticle.bindValue(3, storedPayloadBytes(event.bytes));
            unknownArticle.bindValue(4, event.msgId);
            unknownArticle.bindValue(5, event.error);
            unknownArticle.bindValue(6, stamp);
            unknownArticle.bindValue(7, storedPayloadBytes(event.bodyBytes));
            if (!execPrepared(unknownArticle))
                return false;

            unknownAttempt.bindValue(0, event.error);
            unknownAttempt.bindValue(1, stamp);
            unknownAttempt.bindValue(2, event.fileId);
            unknownAttempt.bindValue(3, event.part);
            unknownAttempt.bindValue(4, event.msgId);
            if (!execPrepared(unknownAttempt))
                return false;
            break;
        }
    }

    if (!db.commit()) {
        setError(error, db);
        return false;
    }
    return true;
}

//! Sessions whose lock is still held next to the database, this one included:
//! their posts are theirs, whatever a crashed run left elsewhere. An owner
//! whose vitality cannot be told is spared too.
QStringList PostHistoryStore::liveOwners() const
{
    QStringList live;
    if (!_ownerId.isEmpty())
        live << _ownerId;
    if (_dbPath.isEmpty())
        return live;
    for (const QString &owner : queue::OwnerLock::ownersOnDisk(_dbPath))
        if (owner != _ownerId
            && queue::OwnerLock::probe(_dbPath, owner) != queue::OwnerLock::Vitality::Dead)
            live << owner;
    return live;
}

bool PostHistoryStore::markPostCrashedArticlesUnknown(QString *error)
{
    // Opened first: the locks are looked for by the file SQLite opened.
    return initialize(error) && normalizeInterruptedPosts(liveOwners(), error);
}

bool PostHistoryStore::cleanupInvalidResumePosts(QString *error)
{
    return initialize(error) && cleanupInvalidResumePosts(liveOwners(), error);
}

namespace {

PostHistoryStore::PostSummary summaryFromQuery(const QSqlQuery &q, bool forceResumable = false)
{
    PostHistoryStore::PostSummary s;
    s.id               = valueI64(q,  "id");
    s.nzbName          = valueString(q, "nzb_name");
    s.nzbPath          = valueString(q, "nzb_path");
    s.status           = valueString(q, "status");
    s.groups           = valueString(q, "groups_text");
    s.createdAt        = valueString(q, "created_at");
    s.finishedAt       = valueString(q, "finished_at");
    s.sizeBytes        = valueI64(q,  "size_bytes");
    s.nbFiles          = valueInt(q,  "nb_files");
    s.nbArticles       = valueInt(q,  "nb_articles");
    s.nbFailedArticles = valueInt(q,  "nb_failed_articles");
    s.hasPassword      = valueBool(q, "has_password");
    s.passwordStored   = valueBool(q, "password_stored");
    s.resumable        = forceResumable ||
                         valueString(q, "resume_state") == QStringLiteral("resumable");
    s.resumeReason     = valueString(q, "resume_reason");
    s.avgSpeed         = valueString(q, "avg_speed");
    s.foreign = valueBool(q, "left_to_newer");
    return s;
}

void appendListFilterSql(QString *sql, const PostHistoryStore::ListFilter &f)
{
    if (!f.status.isEmpty())
        *sql += QStringLiteral(" AND p.status=:status");
    if (!f.search.isEmpty())
        *sql += QStringLiteral(
                    " AND (p.nzb_name LIKE :search OR p.rar_name LIKE :search "
                    "OR p.nzb_path LIKE :search)");
    if (!f.group.isEmpty())
        *sql += QStringLiteral(
                    " AND EXISTS (SELECT 1 FROM post_groups pg "
                    "WHERE pg.post_id=p.id AND pg.group_name=:group)");
    if (f.onlyWithPassword)
        *sql += QStringLiteral(" AND p.has_password=1");
    if (f.onlyWithErrors)
        *sql += QStringLiteral(" AND p.nb_failed_articles>0");
    if (!f.dateFrom.isEmpty())
        *sql += QStringLiteral(" AND p.created_at>=:dateFrom");
    if (!f.dateTo.isEmpty())
        *sql += QStringLiteral(" AND p.created_at<=:dateTo");
}

void bindListFilterValues(QSqlQuery *q, const PostHistoryStore::ListFilter &f)
{
    if (!f.status.isEmpty())
        q->bindValue(QStringLiteral(":status"), f.status);
    if (!f.search.isEmpty())
        q->bindValue(QStringLiteral(":search"), QStringLiteral("%%1%").arg(f.search));
    if (!f.group.isEmpty())
        q->bindValue(QStringLiteral(":group"), f.group);
    if (!f.dateFrom.isEmpty())
        q->bindValue(QStringLiteral(":dateFrom"), dayBegins(f.dateFrom));
    if (!f.dateTo.isEmpty())
        q->bindValue(QStringLiteral(":dateTo"), dayEnds(f.dateTo));
}

} // anonymous namespace

QList<PostHistoryStore::PostSummary> PostHistoryStore::listPosts(const ListFilter &f,
                                                                 QString *error)
{
    QList<PostSummary> out;
    if (!initialize(error))
        return out;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);

    // Every derived column before p.*: a column a newer ngPost adds to posts
    // under one of their names is never read in their place (indexOf takes
    // the first).
    QString sql = QStringLiteral(
                      "SELECT COALESCE(group_concat(DISTINCT g.group_name), '') AS groups_text, ")
        + foreignPostSql(QStringLiteral("p"))
        + QStringLiteral(" AS left_to_newer, p.* FROM posts p LEFT JOIN post_groups g ON "
                         "g.post_id=p.id WHERE 1=1");

    appendListFilterSql(&sql, f);

    sql += QStringLiteral(" GROUP BY p.id ORDER BY p.created_at DESC, p.id DESC");
    if (f.limit > 0)
        sql += QStringLiteral(" LIMIT :limit OFFSET :offset");

    QSqlQuery q(db);
    if (!q.prepare(sql)) {
        setError(error, q);
        return out;
    }
    bindListFilterValues(&q, f);
    if (f.limit > 0) {
        q.bindValue(QStringLiteral(":limit"), f.limit);
        q.bindValue(QStringLiteral(":offset"), f.offset > 0 ? f.offset : 0);
    }
    if (!q.exec()) {
        setError(error, q);
        return out;
    }
    while (q.next())
        out << summaryFromQuery(q);
    if (q.lastError().isValid()) {
        setError(error, q);
        out.clear();
    }
    q.finish();
    return out;
}

bool PostHistoryStore::hasPostsAfter(const ListFilter &f, QString *error)
{
    if (!initialize(error))
        return false;
    if (f.limit <= 0)
        return false;

    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);

    QString sql = QStringLiteral("SELECT 1 FROM posts p WHERE 1=1");
    appendListFilterSql(&sql, f);
    sql += QStringLiteral(" ORDER BY p.created_at DESC, p.id DESC LIMIT 1 OFFSET :offset");

    QSqlQuery q(db);
    if (!q.prepare(sql)) {
        setError(error, q);
        return false;
    }
    bindListFilterValues(&q, f);
    q.bindValue(QStringLiteral(":offset"), (f.offset > 0 ? f.offset : 0) + f.limit);
    if (!q.exec()) {
        setError(error, q);
        return false;
    }

    const bool hasMore = q.next();
    if (q.lastError().isValid()) {
        setError(error, q);
        return false;
    }
    q.finish();
    return hasMore;
}

QList<PostHistoryStore::PostSummary> PostHistoryStore::listPosts(const QString &status,
                                                                 const QString &search,
                                                                 bool onlyWithPassword,
                                                                 QString *error)
{
    ListFilter f;
    f.status           = status;
    f.search           = search;
    f.onlyWithPassword = onlyWithPassword;
    return listPosts(f, error);
}

QString PostHistoryStore::resumableSql()
{
    // Never what a newer ngPost left (foreignPostSql).
    return QStringLiteral("(NOT %1 AND (p.resume_state='resumable' OR p.status IN "
                          "('partial','resumable','unknown')) "
                          "AND EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=p.id) "
                          "AND (EXISTS (SELECT 1 FROM post_files f WHERE f.post_id=p.id "
                          "  AND (f.total_articles > (SELECT COUNT(*) FROM post_articles a WHERE "
                          "a.file_id=f.id) "
                          "       OR EXISTS (SELECT 1 FROM post_articles a WHERE a.file_id=f.id "
                          "                  AND a.status!='posted'))) "
                          // Everything posted but never finalized: its NZB still to publish
                          // (lot C6.5).
                          "  OR NOT EXISTS (SELECT 1 FROM post_runs r WHERE r.post_id=p.id "
                          "                 AND r.finalization_state='complete')))")
        .arg(foreignPostSql(QStringLiteral("p")));
}

QList<PostHistoryStore::PostSummary> PostHistoryStore::resumeCandidates(QString *error)
{
    QList<PostSummary> out;
    if (!initialize(error))
        return out;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral(
                    "SELECT COALESCE(group_concat(DISTINCT g.group_name), '') AS groups_text, "
                    "0 AS left_to_newer, p.* "
                    "FROM posts p LEFT JOIN post_groups g ON g.post_id=p.id "
                    "WHERE %1 "
                    "GROUP BY p.id ORDER BY p.created_at DESC")
                    .arg(resumableSql()))) {
        setError(error, q);
        return out;
    }
    while (q.next())
        out << summaryFromQuery(q, /*forceResumable=*/true);
    if (q.lastError().isValid()) {
        setError(error, q);
        out.clear();
    }
    q.finish();
    return out;
}

QList<PostHistoryStore::DayStats> PostHistoryStore::statsByDay(const QString &dateFrom,
                                                               const QString &dateTo,
                                                               const QString &group,
                                                               QString *error)
{
    QList<DayStats> out;
    if (!initialize(error))
        return out;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);

    QString sql = QStringLiteral(
        "SELECT COALESCE(date(p.created_at,'localtime'),substr(p.created_at,1,10)) AS day,"
        " COUNT(*) AS nb_posts,"
        " SUM(p.nb_failed_articles) AS nb_failed,"
        " SUM(p.size_bytes) AS total_bytes,"
        " CASE WHEN SUM(CASE WHEN p.finished_at IS NOT NULL AND p.started_at IS NOT NULL"
        "   THEN CAST(strftime('%s',p.finished_at) AS REAL)"
        "      - CAST(strftime('%s',p.started_at) AS REAL) ELSE 0 END) > 0"
        " THEN SUM(CASE WHEN p.finished_at IS NOT NULL THEN CAST(p.size_bytes AS REAL) ELSE 0 END)"
        "    / SUM(CASE WHEN p.finished_at IS NOT NULL AND p.started_at IS NOT NULL"
        "        THEN CAST(strftime('%s',p.finished_at) AS REAL)"
        "           - CAST(strftime('%s',p.started_at) AS REAL) ELSE 0 END)"
        " ELSE 0 END AS avg_speed_bps,"
        " SUM(p.status IN ('partial','failed')) AS nb_incomplete,"
        " SUM(p.status='success') AS nb_succeeded"
        " FROM posts p WHERE 1=1");

    if (!dateFrom.isEmpty())
        sql += QStringLiteral(" AND p.created_at>=:dateFrom");
    if (!dateTo.isEmpty())
        sql += QStringLiteral(" AND p.created_at<=:dateTo");
    if (!group.isEmpty())
        sql += QStringLiteral(
                   " AND EXISTS (SELECT 1 FROM post_groups pg"
                   " WHERE pg.post_id=p.id AND pg.group_name=:group)");

    sql += QStringLiteral(" GROUP BY day ORDER BY day ASC");

    QSqlQuery q(db);
    if (!q.prepare(sql)) {
        setError(error, q);
        return out;
    }
    if (!dateFrom.isEmpty())
        q.bindValue(QStringLiteral(":dateFrom"), dayBegins(dateFrom));
    if (!dateTo.isEmpty())
        q.bindValue(QStringLiteral(":dateTo"), dayEnds(dateTo));
    if (!group.isEmpty())
        q.bindValue(QStringLiteral(":group"), group);
    if (!q.exec()) {
        setError(error, q);
        return out;
    }
    while (q.next()) {
        DayStats d;
        d.date        = q.value(0).toString();
        d.nbPosts     = q.value(1).toInt();
        d.nbFailed    = q.value(2).toInt();
        d.totalBytes  = q.value(3).toLongLong();
        d.avgSpeedBps = q.value(4).toDouble();
        d.nbIncomplete = q.value(5).toInt();
        d.nbSucceeded = q.value(6).toInt();
        out << d;
    }
    if (q.lastError().isValid()) {
        setError(error, q);
        out.clear();
    }
    q.finish();
    return out;
}

QList<PostHistoryStore::GroupStats> PostHistoryStore::statsByGroup(const QString &dateFrom,
                                                                   const QString &dateTo,
                                                                   QString *error)
{
    QList<GroupStats> out;
    if (!initialize(error))
        return out;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);

    QString sql = QStringLiteral(
        "SELECT g.group_name, COUNT(DISTINCT p.id) AS nb_posts, SUM(p.size_bytes) AS total_bytes"
        " FROM post_groups g JOIN posts p ON p.id=g.post_id WHERE 1=1");

    if (!dateFrom.isEmpty())
        sql += QStringLiteral(" AND p.created_at>=:dateFrom");
    if (!dateTo.isEmpty())
        sql += QStringLiteral(" AND p.created_at<=:dateTo");

    sql += QStringLiteral(" GROUP BY g.group_name ORDER BY nb_posts DESC");

    QSqlQuery q(db);
    if (!q.prepare(sql)) {
        setError(error, q);
        return out;
    }
    if (!dateFrom.isEmpty())
        q.bindValue(QStringLiteral(":dateFrom"), dayBegins(dateFrom));
    if (!dateTo.isEmpty())
        q.bindValue(QStringLiteral(":dateTo"), dayEnds(dateTo));
    if (!q.exec()) {
        setError(error, q);
        return out;
    }
    while (q.next()) {
        GroupStats s;
        s.group      = q.value(0).toString();
        s.nbPosts    = q.value(1).toInt();
        s.totalBytes = q.value(2).toLongLong();
        out << s;
    }
    if (q.lastError().isValid()) {
        setError(error, q);
        out.clear();
    }
    q.finish();
    return out;
}

QList<PostHistoryStore::PostSummary> PostHistoryStore::topPostsBySize(int n, QString *error)
{
    QList<PostSummary> out;
    if (!initialize(error))
        return out;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral(
                    "SELECT COALESCE(group_concat(DISTINCT g.group_name), '') AS groups_text, "
                    "%2 AS left_to_newer, p.*"
                    " FROM posts p LEFT JOIN post_groups g ON g.post_id=p.id"
                    " WHERE p.status != 'posting'"
                    " GROUP BY p.id ORDER BY p.size_bytes DESC LIMIT %1")
                    .arg(n)
                    .arg(foreignPostSql(QStringLiteral("p"))))) {
        setError(error, q);
        return out;
    }
    while (q.next())
        out << summaryFromQuery(q);
    if (q.lastError().isValid()) {
        setError(error, q);
        out.clear();
    }
    q.finish();
    return out;
}

QStringList PostHistoryStore::allGroups(QString *error)
{
    QStringList out;
    if (!initialize(error))
        return out;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT DISTINCT group_name FROM post_groups ORDER BY group_name"))) {
        setError(error, q);
        return out;
    }
    while (q.next())
        out << q.value(0).toString();
    if (q.lastError().isValid()) {
        setError(error, q);
        out.clear();
    }
    q.finish();
    return out;
}

bool PostHistoryStore::deletePost(qint64 postId, QString *error)
{
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    if (!db.transaction()) {
        if (error)
            *error = db.lastError().text();
        return false;
    }
    // A post whose sources are not back in place is not forgotten. Settled
    // journals and prepared sets go first: their rows keep their parents
    // (ON DELETE RESTRICT). Rows only: no user file is touched.
    const QStringList steps{
        QStringLiteral("SELECT 1 FROM post_source_moves WHERE post_id=? AND state IN "
                       "('planned','moved','blocked')"),
        QStringLiteral("DELETE FROM post_source_moves WHERE post_id=?"),
        QStringLiteral("DELETE FROM post_artifact_sets WHERE post_id=?"),
        QStringLiteral("DELETE FROM posts WHERE id=?"),
    };
    for (int i = 0; i < steps.size(); ++i) {
        QSqlQuery q(db);
        q.prepare(steps.at(i));
        q.addBindValue(postId);
        const bool ok = q.exec();
        if (!ok || (i == 0 && q.next())) {
            if (error)
                *error = ok ? QStringLiteral("source_journal_unsettled: post %1").arg(postId)
                            : q.lastError().text();
            db.rollback();
            return false;
        }
    }
    if (!db.commit()) {
        if (error)
            *error = db.lastError().text();
        db.rollback();
        return false;
    }
    return true;
}

PostInfoData PostHistoryStore::PostInfoRecord::toPostInfoData() const
{
    // The database stores UTC; everything a user reads is local time.
    auto localTime = [](const QString &iso) {
        QDateTime dt = QDateTime::fromString(iso, Qt::ISODate);
        return dt.isValid() ? dt.toLocalTime() : QDateTime();
    };

    PostInfoData data;
    data.nzbPath = nzbPath;
    if (nzbPath.isEmpty()) {
        const QFileInfo named(post.nzbName);
        data.nzbDir.clear();
        data.nzbName     = named.completeBaseName();
        data.nzbFileName = named.fileName();
    } else {
        const QFileInfo onDisk(nzbPath);
        data.nzbDir      = onDisk.absolutePath();
        data.nzbName     = onDisk.completeBaseName();
        data.nzbFileName = onDisk.fileName();
        if (data.nzbName.isEmpty())
            data.nzbName = QFileInfo(post.nzbName).completeBaseName();
    }

    data.rarName   = rarName;
    data.rarPass   = rarPass;
    data.groups    = post.groups;
    data.nzbPoster = from;
    data.status    = post.status;
    data.avgSpeed  = post.avgSpeed;

    data.originalPath = info.sourcePath.isEmpty() ? QString()
                                                  : QFileInfo(info.sourcePath).absolutePath();
    data.sourcePath   = info.sourcePath;
    data.originalName = info.originalName;
    data.appVersion   = info.appVersion;

    data.postSizeBytes = info.postSizeBytes; // < 0 stays "not recorded"
    data.legacySizeBytes = post.sizeBytes < 0 ? 0 : static_cast<quint64>(post.sizeBytes);
    data.par2Pct         = info.par2Pct;
    data.nbFiles          = static_cast<uint>(post.nbFiles < 0 ? 0 : post.nbFiles);
    data.nbArticles       = static_cast<uint>(post.nbArticles < 0 ? 0 : post.nbArticles);
    data.nbArticlesFailed = static_cast<uint>(post.nbFailedArticles < 0 ? 0 : post.nbFailedArticles);
    data.nbArticlesPosted = static_cast<uint>(nbArticlesPosted < 0 ? 0 : nbArticlesPosted);
    data.durationSec   = info.activeSeconds < 0 ? 0 : info.activeSeconds;
    data.historyPostId = post.id;

    // Old rows had no post_info/real start timestamp, so created_at is the
    // only best-effort value available. A current row with an empty started_at
    // really never began transferring and must stay empty.
    data.startedAt  = localTime(partial && startedAt.isEmpty() ? post.createdAt : startedAt);
    data.finishedAt = localTime(post.finishedAt);

    data.meta    = meta;
    data.inputPaths = filePaths;
    data.partial = partial;
    return data;
}

//! Every metadata entry of @p postId; a read cut short is an error, never
//! metadata taken for all of it (lot C6.5).
static bool readPostMeta(QSqlDatabase &db,
                         qint64 postId,
                         QMap<QString, MetaValue> *meta,
                         QString *error)
{
    QSqlQuery m(db);
    m.prepare(QStringLiteral("SELECT key, value, scope FROM post_meta WHERE post_id=?"));
    m.addBindValue(postId);
    if (!m.exec()) {
        setError(error, m);
        return false;
    }
    while (m.next()) {
        const MetaScope scope = m.value(2).toString() == QStringLiteral("nzb") ? MetaScope::Nzb
                                                                               : MetaScope::Local;
        meta->insert(m.value(0).toString(), MetaValue(m.value(1).toString(), scope));
    }
    if (m.lastError().isValid()) {
        setError(error, m);
        meta->clear();
        return false;
    }
    return true;
}

bool PostHistoryStore::loadPostInfoRecord(qint64 postId, PostInfoRecord *record, QString *error)
{
    if (!record)
        return false;
    *record = PostInfoRecord();
    if (!initialize(error))
        return false;

    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery p(db);
    // Deliberately no join on post_files/post_articles: describing a post does
    // not need them, and a big post has hundreds of thousands of article rows.
    // p.* last, as in listPosts().
    p.prepare(QStringLiteral("SELECT COALESCE(group_concat(g.group_name, ','), '') AS groups_text,"
                             "(SELECT COUNT(*) FROM post_files f "
                             " JOIN post_articles a ON a.file_id=f.id "
                             " WHERE f.post_id=p.id AND a.status='posted') AS nb_articles_posted,"
                             "i.post_id AS info_id, i.par2_pct, i.post_size_bytes,"
                             "i.active_seconds, i.article_size_bytes, i.source_path,"
                             "i.original_name, i.app_version, p.* "
                             "FROM posts p "
                             "LEFT JOIN post_groups g ON g.post_id=p.id "
                             "LEFT JOIN post_info i ON i.post_id=p.id "
                             "WHERE p.id=? GROUP BY p.id"));
    p.addBindValue(postId);
    if (!p.exec()) {
        setError(error, p);
        return false;
    }
    if (!p.next()) {
        if (error)
            *error = QStringLiteral("history post %1 was not found").arg(postId);
        return false;
    }

    record->post.id = postId;
    record->post.nzbName = valueString(p, "nzb_name");
    record->post.status = valueString(p, "status");
    record->post.groups = valueString(p, "groups_text");
    record->post.createdAt = valueString(p, "created_at");
    record->post.finishedAt = valueString(p, "finished_at");
    record->post.avgSpeed = valueString(p, "avg_speed");
    record->post.sizeBytes = valueI64(p, "size_bytes");
    record->post.nbFiles = valueInt(p, "nb_files");
    record->post.nbArticles = valueInt(p, "nb_articles");
    record->post.nbFailedArticles = valueInt(p, "nb_failed_articles");
    record->post.hasPassword = valueBool(p, "has_password");
    record->post.passwordStored = valueBool(p, "password_stored");
    record->startedAt = valueString(p, "started_at");
    record->nzbPath = valueString(p, "nzb_path");
    record->rarName = valueString(p, "rar_name");
    // As loadPostDetails(): only a password said to be this post's (lot C6.4).
    record->rarPass = record->post.passwordStored ? valueString(p, "rar_pass") : QString();
    record->from = valueString(p, "from_addr");
    record->nbArticlesPosted = valueInt(p, "nb_articles_posted");

    // No post_info row: the post was made before this ngPost version. Its
    // facts cannot be reconstructed, they stay empty and the record says so.
    record->partial = p.value(p.record().indexOf(QStringLiteral("info_id"))).isNull();
    if (!record->partial) {
        const QVariant par2 = p.value(p.record().indexOf(QStringLiteral("par2_pct")));
        const QVariant size = p.value(p.record().indexOf(QStringLiteral("post_size_bytes")));
        const QVariant active = p.value(p.record().indexOf(QStringLiteral("active_seconds")));
        const QVariant articleSize =
            p.value(p.record().indexOf(QStringLiteral("article_size_bytes")));
        record->info.par2Pct = par2.isNull() ? -1 : par2.toInt();
        record->info.postSizeBytes = size.isNull() ? -1 : size.toLongLong();
        record->info.activeSeconds = active.isNull() ? -1 : active.toLongLong();
        record->info.articleSizeBytes = articleSize.isNull() ? -1 : articleSize.toLongLong();
        record->info.sourcePath = valueString(p, "source_path");
        record->info.originalName = valueString(p, "original_name");
        record->info.appVersion = valueString(p, "app_version");
    }
    p.finish();

    if (!readPostMeta(db, postId, &record->meta, error))
        return false;

    QSqlQuery files(db);
    files.prepare(QStringLiteral("SELECT original_path FROM post_files WHERE post_id=? "
                                 "ORDER BY ordinal"));
    files.addBindValue(postId);
    if (!files.exec()) {
        setError(error, files);
        return false;
    }
    while (files.next()) {
        const QString path = files.value(0).toString();
        if (!path.isEmpty())
            record->filePaths << path;
    }
    if (files.lastError().isValid()) {
        setError(error, files);
        record->filePaths.clear();
        return false;
    }
    return true;
}

namespace
{

//! The files of post @p postId and their articles, into @p details.
bool readPostFiles(QSqlDatabase &db,
                   qint64 postId,
                   PostHistoryStore::PostDetails *details,
                   QString *error)
{
    QSqlQuery f(db);
    f.prepare(QStringLiteral("SELECT * FROM post_files WHERE post_id=? ORDER BY ordinal"));
    f.addBindValue(postId);
    if (!f.exec()) {
        setError(error, f);
        return false;
    }
    while (f.next()) {
        PostHistoryStore::FileSummary fs;
        fs.id = valueI64(f, "id");
        fs.ordinal = valueInt(f, "ordinal");
        fs.originalPath = valueString(f, "original_path");
        fs.postedName = valueString(f, "posted_name");
        fs.sizeBytes = valueI64(f, "size_bytes");
        fs.mtimeEpoch = valueI64(f, "mtime_epoch");
        fs.totalArticles = valueInt(f, "total_articles");
        fs.groups = valueString(f, "groups_text");
        fs.status = valueString(f, "status");
        details->files << fs;
    }
    if (f.lastError().isValid()) {
        setError(error, f);
        f.finish();
        return false;
    }
    f.finish();

    for (const PostHistoryStore::FileSummary &fs : std::as_const(details->files)) {
        QSqlQuery a(db);
        a.prepare(QStringLiteral("SELECT * FROM post_articles WHERE file_id=? ORDER BY part"));
        a.addBindValue(fs.id);
        if (!a.exec()) {
            setError(error, a);
            return false;
        }
        while (a.next()) {
            PostHistoryStore::ArticleSummary as;
            as.fileId = fs.id;
            as.part = valueInt(a, "part");
            as.pos = valueI64(a, "pos");
            as.bytes = valueI64(a, "bytes");
            as.bodyBytes = valueI64(a, "body_bytes");
            as.msgId = valueString(a, "msg_id");
            as.status = valueString(a, "status");
            details->articlesByFile[fs.id] << as;
        }
        if (a.lastError().isValid()) {
            setError(error, a);
            a.finish();
            return false;
        }
        a.finish();
    }
    return true;
}

} // namespace

bool PostHistoryStore::loadPostDetails(qint64 postId, PostDetails *details, QString *error)
{
    if (!details)
        return false;
    *details = PostDetails();
    if (!initialize(error))
        return false;
    QSqlDatabase db = dbFor(_connectionName(), _dbPath, error);
    QSqlQuery p(db);
    p.prepare(
        // p.* last, as in listPosts().
        QStringLiteral("SELECT COALESCE(group_concat(g.group_name, ','), '') AS groups_text,"
                       "i.par2_pct AS info_par2_pct,"
                       "i.article_size_bytes AS info_article_size_bytes,"
                       "i.transfer_manifest_files AS info_manifest_files,"
                       "COALESCE(i.transfer_manifest_complete, 0) AS info_manifest_engaged,"
                       "%1 AS left_to_newer, p.* "
                       "FROM posts p LEFT JOIN post_groups g ON g.post_id=p.id "
                       "LEFT JOIN post_info i ON i.post_id=p.id "
                       "WHERE p.id=? GROUP BY p.id")
            .arg(foreignPostSql(QStringLiteral("p"))));
    p.addBindValue(postId);
    if (!p.exec()) {
        setError(error, p);
        return false;
    }
    if (!p.next()) {
        if (error)
            *error = QStringLiteral("history post %1 was not found").arg(postId);
        return false;
    }
    details->post.id = postId;
    const QVariant engaged = p.value(QStringLiteral("info_manifest_files"));
    details->engagedFiles = engaged.isNull() ? -1 : engaged.toInt();
    details->manifestEngaged = p.value(QStringLiteral("info_manifest_engaged")).toInt() != 0;
    details->post.nzbName = valueString(p, "nzb_name");
    details->post.status = valueString(p, "status");
    details->post.groups = valueString(p, "groups_text");
    details->post.createdAt = valueString(p, "created_at");
    details->post.finishedAt = valueString(p, "finished_at");
    details->post.sizeBytes = valueI64(p, "size_bytes");
    details->post.nbFiles = valueInt(p, "nb_files");
    details->post.nbArticles = valueInt(p, "nb_articles");
    details->post.nbFailedArticles = valueInt(p, "nb_failed_articles");
    details->post.hasPassword = valueBool(p, "has_password");
    details->post.passwordStored = valueBool(p, "password_stored");
    details->post.resumable = valueString(p, "resume_state") == QStringLiteral("resumable");
    details->post.resumeReason = valueString(p, "resume_reason");
    details->post.foreign = valueBool(p, "left_to_newer");
    details->nzbPath = valueString(p, "nzb_path");
    details->rarName = valueString(p, "rar_name");
    // Only a password said to be this post's: one an edit replaced while the
    // history kept none is never read back (lot C6.4).
    details->rarPass = details->post.passwordStored ? valueString(p, "rar_pass") : QString();
    details->passwordOrigin = valueString(p, "password_origin");
    details->from = valueString(p, "from_addr");
    details->obfuscateArticles = valueBool(p, "obfuscate_articles");
    details->obfuscateFileName = valueBool(p, "obfuscate_file_name");
    details->doCompress = valueBool(p, "do_compress");
    details->doPar2 = valueBool(p, "do_par2");
    {
        const QVariant par2 = p.value(p.record().indexOf(QStringLiteral("info_par2_pct")));
        details->par2Pct = par2.isNull() ? -1 : par2.toInt();
        const QVariant articleSize =
            p.value(p.record().indexOf(QStringLiteral("info_article_size_bytes")));
        details->articleSizeWasStored = !articleSize.isNull();
        details->articleSizeBytes = articleSize.isNull() ? -1 : articleSize.toLongLong();
    }
    p.finish();

    if (!readPostFiles(db, postId, details, error))
        return false;
    details->articleSizeBytes = resolveArticleSizeBytes(*details, details->articleSizeBytes);
    return true;
}

bool PostHistoryStore::exportCsv(QTextStream &stream, bool includePasswords, QString *error)
{
    const QList<PostSummary> posts = listPosts(QString(), QString(), false, error);
    if (error && !error->isEmpty())
        return false;
    stream << "id;date;nzb name;status;size;avg. speed;archive name;archive pass;groups;from\n";
    for (const PostSummary &summary : posts) {
        PostDetails details;
        QString err;
        if (!loadPostDetails(summary.id, &details, &err))
            continue;
        stream << summary.id << ';'
               << summary.createdAt << ';'
               << summary.nzbName << ';'
               << summary.status << ';'
               << summary.sizeBytes << ';'
               << "" << ';'
               << details.rarName << ';'
               << (includePasswords ? details.rarPass : (summary.hasPassword ? "***" : "")) << ';'
               << summary.groups << ';'
               << details.from << '\n';
    }
    return true;
}

bool PostHistoryStore::importLegacyCsv(const QString &path, QString *error)
{
    if (!initialize(error))
        return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        if (error)
            *error = QStringLiteral("cannot open legacy csv: %1").arg(path);
        return false;
    }
    QTextStream in(&file);
    bool first = true;
    while (!in.atEnd()) {
        const QString line = in.readLine();
        if (line.trimmed().isEmpty())
            continue;
        const QStringList cols = line.split(';');
        if (first && cols.value(0).contains(QStringLiteral("date"), Qt::CaseInsensitive)) {
            first = false;
            continue;
        }
        first = false;
        PostRecord rec;
        rec.nzbName = cols.value(1);
        rec.rarName = cols.value(4);
        rec.rarPass = cols.value(5);
        rec.hasPassword = !rec.rarPass.isEmpty();
        rec.passwordOrigin = rec.hasPassword ? QStringLiteral("legacy_csv") : QStringLiteral("absent");
        rec.groups = cols.value(6).split(',', Qt::SkipEmptyParts);
        rec.from = cols.value(7);
        const qint64 postId = createPost(rec, error);
        if (!postId)
            return false;
        updatePostStatus(postId, QStringLiteral("success"), 0, 0, 0, 0, cols.value(3), error);
    }
    return true;
}

// --- access for PostHistoryStoreQueue.cpp ---------------------------------------------

void PostHistoryStore::withBusyTimeout(int ms, const std::function<void()> &work)
{
    // Every connection this thread takes meanwhile waits that long, not the
    // usual time; the next one taken after waits the usual time again.
    const int previous = tBusyTimeoutOverrideMs;
    tBusyTimeoutOverrideMs = ms;
    work();
    tBusyTimeoutOverrideMs = previous;
    QString ignored;
    if (_initialized) {
        QSqlDatabase db = _database(&ignored); // sets the usual wait back
        Q_UNUSED(db)
    }
}

QSqlDatabase PostHistoryStore::_database(QString *error)
{
    return dbFor(_connectionName(), _dbPath, error);
}

QString PostHistoryStore::_now()
{
    return nowIso();
}

void PostHistoryStore::_setQueryError(QString *error, const QSqlQuery &q)
{
    setError(error, q);
}
