// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// The upgrade of a history an older ngPost wrote (history/HistoryUpgrade.h):
// one connection reserves it, backs it up, converts it and lets it go, so that
// what is backed up is what is converted.
//
//========================================================================

#include "history/HistoryUpgrade.h"
#include "history/PostHistoryStore.h"
#include "utils/AtomicPublish.h"
#include "utils/NoReplaceRename.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStorageInfo>
#include <QUuid>

#include <algorithm>
#include <utility>

using historyupgrade::Facts;
using historyupgrade::Outcome;
using historyupgrade::Report;
using historyupgrade::Request;
using historyupgrade::Room;
using historyupgrade::Step;

namespace
{

constexpr qint64 kMiB = 1024LL * 1024;
//! Another ngPost only passing by is waited for, not one left open.
constexpr int kReservationTimeoutMs = 3000;
constexpr int kFirstSchemaWithArticlesWithoutRowId = 5;

#ifdef NGPOST_TESTING
std::function<qint64(const QString &)> &freeBytesForTest()
{
    static std::function<qint64(const QString &)> hook;
    return hook;
}
#endif

qint64 freeBytes(const QString &folder)
{
#ifdef NGPOST_TESTING
    if (freeBytesForTest())
        return freeBytesForTest()(folder);
#endif
    const QStorageInfo volume(folder);
    return volume.isValid() && volume.isReady() ? volume.bytesAvailable() : -1;
}

bool sameVolume(const QString &a, const QString &b)
{
    const QStorageInfo first(a);
    const QStorageInfo second(b);
    // Not told apart: the needs add up, the careful reading.
    return !first.isValid() || !second.isValid() || first.device() == second.device();
}

//! The first value of @p sql, or nullopt with @p error.
std::optional<QVariant> valueOf(QSqlDatabase &db, const QString &sql, QString *error)
{
    QSqlQuery q(db);
    if (q.exec(sql) && q.next())
        return q.value(0);
    if (error)
        *error = q.lastError().isValid() ? q.lastError().text()
                                         : QStringLiteral("no answer to: %1").arg(sql);
    return std::nullopt;
}

std::optional<qint64> numberOf(QSqlDatabase &db, const QString &sql, QString *error)
{
    const std::optional<QVariant> value = valueOf(db, sql, error);
    return value ? std::optional<qint64>(value->toLongLong()) : std::nullopt;
}

//! How many rows @p table has; 0 without that table.
std::optional<qint64> rowsOf(QSqlDatabase &db, const QString &table, QString *error)
{
    const std::optional<qint64> there = numberOf(
        db,
        QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='%1'")
            .arg(table),
        error);
    if (!there || *there == 0)
        return there;
    return numberOf(db, QStringLiteral("SELECT COUNT(*) FROM %1").arg(table), error);
}

//! The articles of no file. By file id, one index search each: a history may
//! hold millions of articles, for a few files.
std::optional<qint64> orphanArticles(QSqlDatabase &db, QString *error)
{
    for (const char *table : { "post_articles", "post_files" }) {
        const std::optional<qint64> there = numberOf(
            db,
            QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='%1'")
                .arg(QLatin1String(table)),
            error);
        if (!there || *there == 0)
            return there;
    }
    return numberOf(
        db,
        QStringLiteral(
            "WITH RECURSIVE ids(id) AS (SELECT MIN(file_id) FROM post_articles UNION ALL "
            "SELECT (SELECT MIN(file_id) FROM post_articles WHERE file_id > ids.id) FROM ids "
            "WHERE ids.id IS NOT NULL) "
            "SELECT COALESCE(SUM((SELECT COUNT(*) FROM post_articles a WHERE a.file_id=ids.id)), "
            "0) "
            "FROM ids WHERE ids.id IS NOT NULL "
            "AND NOT EXISTS (SELECT 1 FROM post_files f WHERE f.id=ids.id)"),
        error);
}

//! SQLITE_BUSY or SQLITE_LOCKED, extended codes included.
bool isBusy(const QSqlError &error)
{
    const int code = error.nativeErrorCode().toInt() & 0xff;
    return code == 5 || code == 6;
}

//! How many rows each table holds: a backup's are its history's.
using Census = QMap<QString, qint64>;

std::optional<Census> censusOf(QSqlDatabase &db, QString *error)
{
    QStringList tables;
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT name FROM sqlite_master WHERE type='table' AND name NOT "
                               "LIKE 'sqlite!_%' ESCAPE '!'"))) {
        if (error)
            *error = q.lastError().text();
        return std::nullopt;
    }
    while (q.next())
        tables << q.value(0).toString();
    q.finish();
    Census census;
    for (QString name : std::as_const(tables)) {
        name.replace(QLatin1Char('"'), QLatin1String("\"\""));
        const auto rows = numberOf(db,
                                   QStringLiteral("SELECT COUNT(*) FROM \"%1\"").arg(name),
                                   error);
        if (!rows)
            return std::nullopt;
        census.insert(name, *rows);
    }
    return census;
}

//! The parts of backup @p first that runs cut short left next to it.
void dropLeftovers(const QString &first)
{
    QDir home = QFileInfo(first).dir();
    const QRegularExpression ours(
        QRegularExpression::anchoredPattern(QRegularExpression::escape(QFileInfo(first).fileName())
                                            + QStringLiteral("\\.part-[0-9a-f]{8}")));
    const QStringList files = home.entryList(QDir::Files | QDir::Hidden);
    for (const QString &name : files)
        if (ours.match(name).hasMatch())
            home.remove(name);
}

//! An empty file SQLite writes the backup into, its owner's alone from the
//! start: it holds the archive passwords.
bool createPrivateFile(const QString &path, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        *error = QStringLiteral("%1: %2").arg(path, file.errorString());
        return false;
    }
    // Best effort, as for the history itself: some file systems have no rights.
    if (!file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
        qWarning().noquote()
            << QStringLiteral("[PostHistoryStore] could not restrict '%1' to its owner; it may be "
                              "readable by other users of this machine")
                   .arg(path);
    return true;
}

//! The very file @p facts were read from, not another put in its place since.
bool isFileTold(const QString &file, const Facts &facts)
{
    const auto identity = NativeFileIdentity::of(file);
    return file == facts.file && identity && facts.identity && identity->sameFile(*facts.identity);
}

//! Runs @p work on a read only connection of its own to @p file.
template <typename Work>
bool readOnly(const QString &file, QString *error, Work work)
{
    const QString name = QStringLiteral("ngpost_upgrade_%1")
                             .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    bool done = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
        db.setDatabaseName(file);
        if (db.open()) {
            done = work(db);
        } else if (error) {
            *error = db.lastError().text();
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return done;
}

//! Whether the history in @p file is of this version, read by @p own while that
//! one holds it.
bool isCurrent(const QString &file, QSqlDatabase &own)
{
    const auto current = [](QSqlDatabase &db) {
        const auto version = valueOf(db,
                                     QStringLiteral(
                                         "SELECT value FROM schema_meta WHERE key='version'"),
                                     nullptr);
        return version && version->toInt() >= PostHistoryStore::kSchemaVersion;
    };
    return own.isOpen() ? current(own) : readOnly(file, nullptr, current);
}

//! "<history>.v5-backup" in @p folder, with a number when there is one already.
QString backupName(const QString &folder, const QString &history, int schema, int number)
{
    const QString name =
        QStringLiteral("%1.v%2-backup").arg(QFileInfo(history).fileName()).arg(schema);
    return QDir(folder).filePath(number < 2 ? name : QStringLiteral("%1-%2").arg(name).arg(number));
}

//! Gives @p written its name, never the place of another file. Empty when it
//! could not.
QString publishBackup(const QString &written, const QString &folder, const Facts &facts)
{
    for (int number = 1; number < 1000; ++number) {
        QString name = backupName(folder, facts.file, facts.schema, number);
        if (QFileInfo::exists(name) || QFileInfo(name).isSymLink())
            continue;
        const noreplace::Result result = noreplace::rename(written, name);
        if (result == noreplace::Result::Exists)
            continue;
        // Qt's own never replaces a file either.
        if (result != noreplace::Result::Renamed && !QFile::rename(written, name))
            return {};
        // A name a power cut could still take away is no backup yet.
        if (noreplace::syncDirectory(folder))
            return name;
        QFile::remove(name);
        return {};
    }
    return {};
}

} // namespace

#ifdef NGPOST_TESTING
void historyupgrade::setFreeBytesForTest(std::function<qint64(const QString &)> freeBytes)
{
    freeBytesForTest() = std::move(freeBytes);
}
#endif

bool historyupgrade::belongsTo(const QString &file, const QString &history)
{
    if (history.isEmpty())
        return false;
    const QFileInfo seen(file), own(history);
    // A backup by its name, in whatever folder it was asked for; the lock of a
    // running ngPost (queue::OwnerLock).
    static const QRegularExpression made(QRegularExpression::anchoredPattern(
        QStringLiteral("\\.v[0-9]+-backup(-[0-9]+|\\.part-[0-9a-f]{8})?|\\.owner-.+\\.lock")));
    for (const QString &name : { own.fileName(), QFileInfo(own.canonicalFilePath()).fileName() })
        if (!name.isEmpty() && seen.fileName().startsWith(name)
            && made.match(seen.fileName().mid(name.size())).hasMatch())
            return true;
    const QString path = seen.canonicalFilePath(), base = own.canonicalFilePath();
    if (path.isEmpty() || base.isEmpty())
        return false;
    for (const char *suffix : { "", "-wal", "-shm", "-journal" })
        if (path == base + QLatin1String(suffix))
            return true;
    // A folder is posted with all it holds.
    return seen.isDir()
        && base.startsWith(path.endsWith(QLatin1Char('/')) ? path : path + QLatin1Char('/'));
}

Room historyupgrade::room(const Facts &facts, const QString &backupFolder)
{
    const QString home = QFileInfo(facts.file).absolutePath();
    Room room;
    room.backupNeeded = facts.usedBytes + std::max(facts.usedBytes / 10, 20 * kMiB);
    // Columns, empty tables and two indexes on the posts, in the journal then
    // in the file. Before v5, the articles are written again whole as well.
    room.conversionNeeded = 16 * kMiB + facts.posts * 1024;
    if (facts.schema < kFirstSchemaWithArticlesWithoutRowId)
        room.conversionNeeded += 2 * facts.usedBytes;
    room.conversionFree = freeBytes(home);
    if (!backupFolder.isEmpty()) {
        room.oneVolume = sameVolume(home, backupFolder);
        room.backupFree = freeBytes(backupFolder);
    }
    return room;
}

bool PostHistoryStore::_readUpgradeFacts(QSqlDatabase &db, Facts *facts, QString *error)
{
    SchemaStamp stamp;
    if (!_readSchemaStamp(db, &stamp, error))
        return false;
    const std::optional<bool> asks = _upgradeAsks(db, stamp, error);
    if (!asks)
        return false;
    facts->needed = *asks;
    facts->schema = stamp.hasVersion ? stamp.version : 1;
    if (!facts->needed)
        return true;
    const auto posts = rowsOf(db, QStringLiteral("posts"), error);
    const auto pages = posts ? numberOf(db, QStringLiteral("PRAGMA page_count"), error)
                             : std::nullopt;
    const auto unused = pages ? numberOf(db, QStringLiteral("PRAGMA freelist_count"), error)
                              : std::nullopt;
    const auto size = unused ? numberOf(db, QStringLiteral("PRAGMA page_size"), error)
                             : std::nullopt;
    if (!size)
        return false;
    facts->posts = *posts;
    facts->usedBytes = (*pages - *unused) * *size;
    facts->orphans = 0;
    if (facts->schema < kFirstSchemaWithArticlesWithoutRowId) {
        const auto orphans = orphanArticles(db, error);
        if (!orphans)
            return false;
        facts->orphans = *orphans;
    }
    return true;
}

std::optional<Facts> PostHistoryStore::upgradeFacts(const QString &configured, QString *error)
{
    Facts facts;
    // No history yet, or a name initialize() refuses anyway, and says why.
    if (configured.isEmpty() || configured == QLatin1String(":memory:")
        || configured.startsWith(QLatin1String("file:"), Qt::CaseInsensitive)
        || !QFileInfo(configured).isFile())
        return facts;
    const std::optional<QString> file = _existingDatabaseFile(configured, error);
    if (!file)
        return std::nullopt;
    facts.file = *file;
    facts.identity = NativeFileIdentity::of(*file);
    const bool read = readOnly(*file, error, [&facts, error](QSqlDatabase &db) {
        // One read transaction: as one commit left it.
        if (!db.transaction()) {
            if (error)
                *error = db.lastError().text();
            return false;
        }
        const bool told = _readUpgradeFacts(db, &facts, error);
        db.rollback();
        return told;
    });
    return read ? std::optional<Facts>(facts) : std::nullopt;
}

QString PostHistoryStore::_backUp(QSqlDatabase &db,
                                  const Request &request,
                                  const historyupgrade::StepFunction &onStep,
                                  QString *error)
{
    const QString &folder = request.backupFolder;
    if (!QDir().mkpath(folder)) {
        *error = QStringLiteral("cannot create the folder %1").arg(folder);
        return {};
    }
    const QString first = backupName(folder, request.facts.file, request.facts.schema, 1);
    const QString part = QStringLiteral("%1.part-%2")
                             .arg(first, QUuid::createUuid().toString(QUuid::Id128).left(8));
    // Next to the history, which is reserved: what a run cut short left there
    // is nobody's.
    if (QFileInfo(folder).canonicalFilePath()
        == QFileInfo(QFileInfo(request.facts.file).absolutePath()).canonicalFilePath())
        dropLeftovers(first);

    if (!createPrivateFile(part, error))
        return {};

    const auto giveUp = [&part](QSqlDatabase &) {
        for (const char *suffix : { "", "-journal", "-wal", "-shm" })
            QFile::remove(part + QLatin1String(suffix));
        return QString();
    };
    onStep(Step::BackingUp, part);
    const std::optional<Census> original = censusOf(db, error);
    if (!original)
        return giveUp(db);
    {
        QSqlQuery vacuum(db);
        vacuum.prepare(QStringLiteral("VACUUM INTO ?"));
        vacuum.addBindValue(part);
        if (!vacuum.exec()) {
            *error = vacuum.lastError().text();
            return giveUp(db);
        }
    }

    onStep(Step::Checking, part);
    const bool whole = readOnly(part, error, [&](QSqlDatabase &backup) {
        SchemaStamp stamp;
        const auto sound = valueOf(backup, QStringLiteral("PRAGMA quick_check(1)"), error);
        if (!sound)
            return false;
        if (sound->toString() != QLatin1String("ok")) {
            *error = QStringLiteral("the backup is damaged: %1").arg(sound->toString());
            return false;
        }
        const std::optional<Census> copied = censusOf(backup, error);
        if (!copied || !_readSchemaStamp(backup, &stamp, error))
            return false;
        if (*copied == *original && (stamp.hasVersion ? stamp.version : 1) == request.facts.schema)
            return true;
        *error = QStringLiteral("the backup does not hold what the history does");
        return false;
    });
    if (!whole)
        return giveUp(db);
    QFile written(part);
    if (!written.open(QIODevice::ReadWrite) || !atomicpublish::syncFile(written)) {
        *error = QStringLiteral("%1: %2").arg(part, written.errorString());
        written.close();
        return giveUp(db);
    }
    written.close();
    QString backup = publishBackup(part, folder, request.facts);
    if (backup.isEmpty()) {
        *error = QStringLiteral("cannot name the backup %1").arg(first);
        return giveUp(db);
    }
    return backup;
}

Report PostHistoryStore::upgrade(const Request &request, const historyupgrade::StepFunction &onStep)
{
    Report report;
    const auto step = [&onStep](Step s, const QString &file) {
        if (onStep)
            onStep(s, file);
    };
    PostHistoryStore store(request.facts.file, true);
    step(Step::Reserving, request.facts.file);
    // The file the user was told about, by its one name.
    const std::optional<QString> file = _existingDatabaseFile(request.facts.file, &report.error);
    if (!file || *file != request.facts.file) {
        report.outcome = Outcome::Changed;
        return report;
    }
    QSqlDatabase db = store._database(&report.error);
    if (!db.isOpen())
        return report;

    // Ours alone until the connection closes: refused while any other program
    // has it open, even idle, an older ngPost included.
    {
        QSqlQuery q(db);
        q.exec(QStringLiteral("PRAGMA busy_timeout=%1").arg(kReservationTimeoutMs));
        if (!q.exec(QStringLiteral("PRAGMA locking_mode=EXCLUSIVE"))
            || !q.exec(QStringLiteral("BEGIN EXCLUSIVE")) || !q.exec(QStringLiteral("COMMIT"))) {
            report.outcome = isBusy(q.lastError()) ? Outcome::InUse : Outcome::ConversionFailed;
            report.error = q.lastError().text();
            return report;
        }
    }

    // What is there now, against what the user agreed to. Only here: a file
    // put in its place until it was opened would be the one reserved.
    if (!isFileTold(*file, request.facts)) {
        report.outcome = Outcome::Changed;
        return report;
    }
    Facts now;
    now.file = *file;
    if (!_readUpgradeFacts(db, &now, &report.error))
        return report;
    if (!now.needed || now.schema != request.facts.schema || now.orphans > request.facts.orphans) {
        report.outcome = Outcome::Changed;
        return report;
    }
    const Room room = historyupgrade::room(now, request.backupFolder);
    if (request.backupFolder.isEmpty() ? !room.enoughToConvert() : !room.enoughForBackup()) {
        report.outcome = Outcome::NoRoom;
        return report;
    }
    if (!request.backupFolder.isEmpty()) {
        report.backup = store._backUp(db, request, step, &report.error);
        if (report.backup.isEmpty()) {
            report.outcome = Outcome::BackupFailed;
            return report;
        }
    }

    step(Step::Converting, *file);
    store._upgradeAgreed = true;
    // A failure after the commit, of this connection alone, undoes nothing: the
    // history says itself what it is now.
    const bool converted = store._execSchema(&report.error) || isCurrent(*file, db);
    report.outcome = converted ? Outcome::Done : Outcome::ConversionFailed;
    return report;
}
