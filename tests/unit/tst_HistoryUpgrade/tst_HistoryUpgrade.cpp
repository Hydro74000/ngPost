// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//
// A history an older ngPost wrote: told about without a change, converted only
// with the user's word, backed up first.

#include "OldHistory.h"
#include "history/HistoryUpgrade.h"
#include "history/PostHistoryStore.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using historyupgrade::Facts;
using historyupgrade::Outcome;
using historyupgrade::Report;
using historyupgrade::Request;
using historyupgrade::Room;
using historyupgrade::Step;

namespace
{

constexpr qint64 kMiB = 1024LL * 1024;

QByteArray bytesOf(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QString schemaOf(const QString &path)
{
    return oldhistory::value(path,
                             QStringLiteral("SELECT value FROM schema_meta WHERE key='version'"))
        .toString();
}

} // namespace

class TestHistoryUpgrade : public QObject
{
    Q_OBJECT

    QScopedPointer<QTemporaryDir> _dir;
    QString _path;

    Facts _facts() const
    {
        QString error;
        const auto facts = PostHistoryStore::upgradeFacts(_path, &error);
        if (!facts)
            qWarning().noquote() << error;
        return facts.value_or(Facts());
    }
    QStringList _backups() const
    {
        return QDir(_dir->path())
            .entryList({ QStringLiteral("*backup*") }, QDir::Files | QDir::Hidden);
    }

private slots:
    void init()
    {
        _dir.reset(new QTemporaryDir);
        QVERIFY(_dir->isValid());
        _path = QDir(QFileInfo(_dir->path()).canonicalFilePath())
                    .filePath(QStringLiteral("history.sqlite"));
    }
    void cleanup() { historyupgrade::setFreeBytesForTest(nullptr); }

    void nothingIsAskedWithoutAnOlderHistoryHoldingSomething()
    {
        QVERIFY(!_facts().needed);
        QVERIFY(!QFileInfo::exists(_path)); // nor created
        QVERIFY(oldhistory::write(_path, 5, 0));
        QVERIFY(!_facts().needed);
        // An empty one is converted by its mere opening, as before.
        {
            PostHistoryStore store(_path, true);
            QString error;
            QVERIFY2(store.initialize(&error), qPrintable(error));
            PostHistoryStore::PostRecord post;
            post.nzbName = QStringLiteral("new");
            QVERIFY2(store.createPost(post, &error) > 0, qPrintable(error));
        }
        QVERIFY(!_facts().needed); // this version's own
        // A newer one this version may open.
        oldhistory::value(_path, QStringLiteral("UPDATE schema_meta SET value='7'"));
        oldhistory::value(_path, QStringLiteral("INSERT INTO schema_meta VALUES('compat','6')"));
        QCOMPARE(schemaOf(_path), QStringLiteral("7"));
        QVERIFY(!_facts().needed);
    }

    void anOlderHistoryIsToldAboutAndNotAByteChanges_data()
    {
        QTest::addColumn<int>("schema");
        QTest::newRow("5.7") << 5;
        QTest::newRow("5.5") << 3;
    }
    void anOlderHistoryIsToldAboutAndNotAByteChanges()
    {
        QFETCH(int, schema);
        QVERIFY(oldhistory::write(_path, schema, 3, schema < 5 ? 4 : 0));
        const QByteArray before = bytesOf(_path);
        const Facts facts = _facts();
        QVERIFY(facts.needed);
        // SQLite tells it with the separators of the system.
        QCOMPARE(QDir::fromNativeSeparators(facts.file), _path);
        QCOMPARE(facts.schema, schema);
        QCOMPARE(facts.posts, 3);
        QCOMPARE(facts.orphans, schema < 5 ? 4 : 0);
        QVERIFY(facts.usedBytes > 0 && facts.usedBytes <= QFileInfo(_path).size());
        // No way round the question: no opening converts it.
        PostHistoryStore store(_path, true);
        QString error;
        QVERIFY(!store.initialize(&error));
        QVERIFY2(error.startsWith(QLatin1String(historyupgrade::kUpgradeRequired)),
                 qPrintable(error));
        PostHistoryStore::PostRecord post;
        post.nzbName = QStringLiteral("new");
        QCOMPARE(store.createPost(post, &error), 0);
        store.closeConnection();
        QCOMPARE(bytesOf(_path), before);
        QCOMPARE(schemaOf(_path), QString::number(schema));
    }

    void articlesOfNoFileAloneAreAskedAbout()
    {
        QVERIFY(oldhistory::write(_path, 3, 0, 2));
        const Facts facts = _facts();
        QVERIFY(facts.needed);
        QCOMPARE(facts.posts, 0);
        QCOMPARE(facts.orphans, 2);
    }

    void theBackupIsTheHistoryAsItWas_data() { anOlderHistoryIsToldAboutAndNotAByteChanges_data(); }
    void theBackupIsTheHistoryAsItWas()
    {
        QFETCH(int, schema);
        QVERIFY(oldhistory::write(_path, schema, 40, schema < 5 ? 3 : 0));
        QList<Step> steps;
        QString error;
        const Report report = PostHistoryStore::upgrade({ _facts(), _dir->path() },
                                                        [&steps](Step step, const QString &file) {
            steps << step;
            QVERIFY(QFileInfo::exists(file));
        });
        QVERIFY2(report.outcome == Outcome::Done, qPrintable(report.error));
        QCOMPARE(steps,
                 QList<Step>(
                     { Step::Reserving, Step::BackingUp, Step::Checking, Step::Converting }));
        const QString name = QStringLiteral("history.sqlite.v%1-backup").arg(schema);
        QCOMPARE(QFileInfo(report.backup).fileName(), name);
        QCOMPARE(_backups(), QStringList{ name });
#ifndef Q_OS_WIN
        QCOMPARE(QFileInfo(report.backup).permissions()
                     & (QFileDevice::ReadGroup | QFileDevice::ReadOther),
                 QFileDevice::Permissions());
#endif
        // The older ngPost finds in it all it left.
        QCOMPARE(schemaOf(report.backup), QString::number(schema));
        QCOMPARE(oldhistory::value(report.backup,
                                   QStringLiteral("SELECT COUNT(*) FROM posts WHERE rar_pass="
                                                  "'secret-' || id"))
                     .toInt(),
                 40);
        QCOMPARE(oldhistory::value(report.backup,
                                   QStringLiteral("SELECT COUNT(*) FROM post_articles"))
                     .toInt(),
                 schema < 5 ? 83 : 80);
        QCOMPARE(oldhistory::value(report.backup,
                                   QStringLiteral("SELECT COUNT(*) FROM pragma_table_info('posts') "
                                                  "WHERE name='owner_id'"))
                     .toInt(),
                 0);
        // This one finds every post, and asks nothing more.
        PostHistoryStore store(_path, true);
        QVERIFY2(store.initialize(&error), qPrintable(error));
        QCOMPARE(store.listPosts({}, &error).size(), 40);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        store.closeConnection();
        QCOMPARE(schemaOf(_path), QString::number(PostHistoryStore::kSchemaVersion));
        QCOMPARE(
            oldhistory::value(_path, QStringLiteral("SELECT COUNT(*) FROM post_articles")).toInt(),
            80);
        QVERIFY(!_facts().needed);
    }

    void aBackupAlreadyThereIsKept()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        const QString taken = _path + QStringLiteral(".v5-backup");
        QFile earlier(taken);
        QVERIFY(earlier.open(QIODevice::WriteOnly) && earlier.write("mine") == 4);
        earlier.close();
        // What a run cut short left goes.
        QFile cut(taken + QStringLiteral(".part-0a1b2c3d"));
        QVERIFY(cut.open(QIODevice::WriteOnly) && cut.write("half") == 4);
        cut.close();
        const Report report = PostHistoryStore::upgrade({ _facts(), _dir->path() });
        QVERIFY2(report.outcome == Outcome::Done, qPrintable(report.error));
        QCOMPARE(report.backup, taken + QStringLiteral("-2"));
        QCOMPARE(bytesOf(taken), QByteArray("mine"));
        QCOMPARE(_backups().size(), 2);
    }

    void withoutABackupOnlyWhenTheUserSaysSo()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        const Report report = PostHistoryStore::upgrade({ _facts(), QString() });
        QVERIFY2(report.outcome == Outcome::Done, qPrintable(report.error));
        QVERIFY(report.backup.isEmpty());
        QVERIFY(_backups().isEmpty());
        QCOMPARE(schemaOf(_path), QString::number(PostHistoryStore::kSchemaVersion));
    }

    void aHistoryOpenElsewhereIsLeftAlone()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        const Facts facts = _facts();
        {
            // Another ngPost, idle: it only has it open.
            QSqlDatabase other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                           QStringLiteral("other"));
            other.setDatabaseName(_path);
            QVERIFY(other.open());
            QSqlQuery q(other);
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM posts")) && q.next());
            q.finish();
            const Report report = PostHistoryStore::upgrade({ facts, _dir->path() });
            QCOMPARE(report.outcome, Outcome::InUse);
            QVERIFY(_backups().isEmpty());
            QVERIFY(q.exec(QStringLiteral("INSERT INTO posts(created_at, nzb_name, status) "
                                          "VALUES('2026', 'later', 'done')")));
            q.finish();
            other.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("other"));
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
        // Closed since: what it wrote meanwhile is in the backup.
        const Report report = PostHistoryStore::upgrade({ facts, _dir->path() });
        QVERIFY2(report.outcome == Outcome::Done, qPrintable(report.error));
        QCOMPARE(
            oldhistory::value(report.backup, QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(),
            3);
    }

    void whileItIsBackedUpNobodyElseWrites()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        bool refused = false;
        const Report report = PostHistoryStore::upgrade({ _facts(), _dir->path() },
                                                        [this, &refused](Step step,
                                                                         const QString &) {
            if (step != Step::Checking)
                return;
            {
                QSqlDatabase other = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                               QStringLiteral("meanwhile"));
                other.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=50"));
                other.setDatabaseName(_path);
                refused = !other.open()
                    || !QSqlQuery(other).exec(QStringLiteral("DELETE FROM posts"));
                other.close();
            }
            QSqlDatabase::removeDatabase(QStringLiteral("meanwhile"));
        });
        QVERIFY2(report.outcome == Outcome::Done, qPrintable(report.error));
        QVERIFY(refused);
        QCOMPARE(oldhistory::value(_path, QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 2);
    }

    void anotherHistoryInItsPlaceIsAskedAbout()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        const Facts told = _facts();
        // Kept, so that its place on the disk is not given again.
        QVERIFY(QFile::rename(_path, _path + QStringLiteral(".first")));
        QVERIFY(oldhistory::write(_path, 5, 7));
        QCOMPARE(PostHistoryStore::upgrade({ told, QString() }).outcome, Outcome::Changed);
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
    }

    void theLeftoversOfAnotherHistoryAreNotTouched()
    {
#ifdef Q_OS_WIN
        QSKIP("no such name on Windows");
#else
        _path = QFileInfo(_path).dir().filePath(QStringLiteral("*.sqlite"));
        QVERIFY(oldhistory::write(_path, 5, 2));
        QFile other(_dir->filePath(QStringLiteral("other.sqlite.v5-backup.part-12345678")));
        QVERIFY(other.open(QIODevice::WriteOnly));
        other.close();
        const Report report = PostHistoryStore::upgrade({ _facts(), _dir->path() });
        QVERIFY2(report.outcome == Outcome::Done, qPrintable(report.error));
        QVERIFY(other.exists());
#endif
    }

    void anotherHistoryPutThereWhileItOpensIsNotConverted()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        const Facts told = _facts();
        const Report report = PostHistoryStore::upgrade({ told, QString() },
                                                        [this](Step step, const QString &) {
            if (step != Step::Reserving)
                return;
            QFile::rename(_path, _path + QStringLiteral(".first"));
            oldhistory::write(_path, 5, 2);
        });
        QCOMPARE(report.outcome, Outcome::Changed);
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
    }

    void theHistoryAndItsBackupsAreKnown()
    {
        using historyupgrade::belongsTo;
        QVERIFY(oldhistory::write(_path, 5, 2));
        const Report report = PostHistoryStore::upgrade({ _facts(), _dir->path() });
        QCOMPARE(report.outcome, Outcome::Done);
        QVERIFY(belongsTo(_path, _path));
        QVERIFY(belongsTo(report.backup, _path));
        QVERIFY(belongsTo(report.backup + QStringLiteral("-2"), _path));
        QVERIFY(belongsTo(report.backup + QStringLiteral(".part-0123abcd"), _path));
        QVERIFY(belongsTo(_path + QStringLiteral(".owner-0123.lock"), _path));
        QVERIFY(belongsTo(_dir->path(), _path)); // posted with all it holds
        QVERIFY(!belongsTo(_path + QStringLiteral(".mkv"), _path));
        QVERIFY(!belongsTo(_dir->filePath(QStringLiteral("holiday.mkv")), _path));
        QVERIFY(!belongsTo(_path, QString()));
    }

    void moreArticlesToLeaveBehindThanToldAreAskedAgain()
    {
        QVERIFY(oldhistory::write(_path, 3, 2, 5));
        Facts told = _facts();
        told.orphans = 4;
        QCOMPARE(PostHistoryStore::upgrade({ told, _dir->path() }).outcome, Outcome::Changed);
        QVERIFY(_backups().isEmpty());
        QCOMPARE(schemaOf(_path), QStringLiteral("3"));
    }

    void theRoomIsCountedBeforeAnythingIsWritten()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        Facts huge = _facts();
        huge.usedBytes = 4000 * kMiB;
        qint64 free = 5000 * kMiB;
        historyupgrade::setFreeBytesForTest([&free](const QString &) { return free; });
        const Room room = historyupgrade::room(huge, _dir->path());
        QCOMPARE(room.backupNeeded, 4400 * kMiB); // a tenth more
        QVERIFY(room.oneVolume);
        QVERIFY(room.conversionNeeded < 20 * kMiB); // whatever its articles take
        QCOMPARE(room.neededWithBackup(), room.backupNeeded + room.conversionNeeded);
        QVERIFY(room.enoughForBackup());
        free = 4400 * kMiB; // the backup alone
        QVERIFY(!historyupgrade::room(huge, _dir->path()).enoughForBackup());
        QVERIFY(historyupgrade::room(huge, _dir->path()).enoughToConvert());
        // Before 5.6 its articles are written again too.
        huge.schema = 3;
        QVERIFY(!historyupgrade::room(huge, _dir->path()).enoughToConvert());
        QVERIFY(historyupgrade::room(huge, QString()).conversionNeeded >= 8000 * kMiB);
        // A volume that does not tell never forbids.
        free = -1;
        QVERIFY(historyupgrade::room(huge, _dir->path()).enoughForBackup());
    }

    void withoutRoomNothingChanges()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        const Facts facts = _facts();
        qint64 free = 20 * kMiB; // converting, not backing up as well
        historyupgrade::setFreeBytesForTest([&free](const QString &) { return free; });
        QCOMPARE(PostHistoryStore::upgrade({ facts, _dir->path() }).outcome, Outcome::NoRoom);
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
        free = kMiB;
        QCOMPARE(PostHistoryStore::upgrade({ facts, QString() }).outcome, Outcome::NoRoom);
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
        QVERIFY(_backups().isEmpty());
        free = 20 * kMiB;
        QCOMPARE(PostHistoryStore::upgrade({ facts, QString() }).outcome, Outcome::Done);
    }

    void aBackupThatFailsConvertsNothing()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        // A file where its folder should be.
        const QString place = _dir->filePath(QStringLiteral("place"));
        QFile file(place);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        const Report report = PostHistoryStore::upgrade({ _facts(), place });
        QCOMPARE(report.outcome, Outcome::BackupFailed);
        QVERIFY(!report.error.isEmpty());
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
    }

    void aConversionThatFailsLeavesTheHistoryAsItWas()
    {
        QVERIFY(oldhistory::write(_path, 5, 2));
        // A table of this version already there, not its own.
        oldhistory::value(_path, QStringLiteral("CREATE TABLE post_artifact_sets(other TEXT)"));
        const Report report = PostHistoryStore::upgrade({ _facts(), _dir->path() });
        QCOMPARE(report.outcome, Outcome::ConversionFailed);
        QVERIFY(!report.error.isEmpty());
        QCOMPARE(schemaOf(_path), QStringLiteral("5"));
        QCOMPARE(oldhistory::value(_path,
                                   QStringLiteral("SELECT COUNT(*) FROM pragma_table_info('posts') "
                                                  "WHERE name='owner_id'"))
                     .toInt(),
                 0);
        QVERIFY(QFileInfo::exists(report.backup));
    }
};

QTEST_GUILESS_MAIN(TestHistoryUpgrade)
#include "tst_HistoryUpgrade.moc"
