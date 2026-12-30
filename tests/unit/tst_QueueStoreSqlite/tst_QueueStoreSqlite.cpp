// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// Queue tables of the history database (schema v6, plan_queue.md §5.5):
// migration, atomic admissions, run succession, removal, reload, secrets.
//
//========================================================================

#include "QueueTestHelpers.h"
#include "history/HistoryQueueStore.h"
#include "history/OrphanClaims.h"
#include "history/PostHistoryStore.h"
#include "queue/OwnerLock.h"
#include "queue/PostQueue.h"
#include "utils/NativeFileIdentity.h"
#include "utils/PathKey.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QProcess>
#include <QSet>
#include <QSysInfo>

#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <thread>
#include <tuple>
#include <vector>

using namespace queue;
using queuetest::makeOptions;

namespace
{
//! F1 of a transferred post: (result, run, duration) are what the store holds.
AttemptResult attempt(qint64 postId,
                      const QString &runId,
                      const QString &result = QStringLiteral("success"),
                      qint64 activeMs = 5000)
{
    AttemptResult a;
    a.postId = postId;
    a.runId = runId;
    a.result = result;
    a.avgSpeed = QStringLiteral("1 MB/s");
    a.activeMs = activeMs;
    return a;
}
} // namespace

class tst_QueueStoreSqlite : public QObject
{
    Q_OBJECT

private:
    //! The identity recorded for @p key among the live references of @p post.
    static QString identityOf(PostHistoryStore &store, qint64 post, const QString &key)
    {
        const auto refs = store.livePathRefs(post);
        for (const PostHistoryStore::PathRef &ref : refs)
            if (ref.key == key)
                return ref.identityJson;
        return QStringLiteral("<none>");
    }

    struct Fixture
    {
        QTemporaryDir dir;
        std::unique_ptr<PostHistoryStore> store;
        std::unique_ptr<HistoryQueueStore> adapter;
        std::unique_ptr<PostQueue> queue;

        explicit Fixture(bool storePasswords = true)
        {
            store = std::make_unique<PostHistoryStore>(dir.filePath(
                                                           QStringLiteral("history.sqlite")),
                                                       storePasswords);
            store->setOwnerId(QStringLiteral("owner-A"));
            adapter = std::make_unique<HistoryQueueStore>(store.get());
            queue = std::make_unique<PostQueue>(adapter.get(), QStringLiteral("queue-A"));
        }
        qint64 add(const QString &name, bool compress = false)
        {
            PersistedQueueOptions o = makeOptions(name, compress);
            o.job.rarPass = QStringLiteral("secret-%1").arg(name);
            o.passwordOrigin = PasswordOrigin::Generated;
            return queue->submit(o, Origin::Quick, 3).postIds.value(0);
        }
        //! One value of the database, through a connection of its own.
        QVariant scalar(const QString &sql, const QVariantList &values = {})
        {
            const QString name = QStringLiteral("probe-%1").arg(++probes);
            QVariant value;
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                db.setDatabaseName(dir.filePath(QStringLiteral("history.sqlite")));
                if (db.open()) {
                    QSqlQuery q(db);
                    q.prepare(sql);
                    for (const QVariant &v : values)
                        q.addBindValue(v);
                    if (q.exec() && q.next())
                        value = q.value(0);
                }
            }
            QSqlDatabase::removeDatabase(name);
            return value;
        }
        int probes = 0;
    };

private slots:
    void freshDatabaseHasTheV6Shape()
    {
        Fixture f;
        QString error;
        QVERIFY2(f.store->initialize(&error), qPrintable(error));
        QCOMPARE(f.scalar(QStringLiteral("SELECT value FROM schema_meta WHERE key='version'"))
                     .toString(),
                 QStringLiteral("6"));
        for (const char *table : { "post_queue",
                                   "post_runs",
                                   "post_queue_orders",
                                   "post_queue_intents",
                                   "post_artifact_sets",
                                   "post_run_artifacts",
                                   "post_source_moves",
                                   "post_path_refs",
                                   "post_source_inventory" })
            QVERIFY2(f.scalar(QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE name=?"),
                              { QLatin1String(table) })
                             .toInt()
                         == 1,
                     table);
    }

    void aV5DatabaseIsMigratedWithItsRows()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("old.sqlite"));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("v5"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('version','5')")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE posts(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "created_at TEXT NOT NULL, started_at TEXT, finished_at TEXT,"
                "nzb_name TEXT NOT NULL, nzb_path TEXT, status TEXT NOT NULL,"
                "rar_pass TEXT, password_stored INTEGER DEFAULT 0, nb_files INTEGER DEFAULT 0)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO posts(created_at, nzb_name, status) "
                                          "VALUES('2026-01-01', 'old', 'done')")));
        }
        QSqlDatabase::removeDatabase(QStringLiteral("v5"));
        PostHistoryStore store(path, true);
        QString error;
        store.agreeToUpgradeForTest();
        QVERIFY2(store.initialize(&error), qPrintable(error));
        HistoryQueueStore adapter(&store);
        QString read;
        const auto snapshot = adapter.loadSnapshot(QStringLiteral("any"), &read);
        QVERIFY2(snapshot, qPrintable(read));
        QCOMPARE(snapshot->entries.size(), 0);
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                    QStringLiteral("check"));
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QSqlQuery q(db);
        QVERIFY(q.exec(QStringLiteral("SELECT nzb_name, owner_id FROM posts")) && q.next());
        QCOMPARE(q.value(0).toString(), QStringLiteral("old"));
        QVERIFY(q.value(1).isNull()); // a legacy post has no owner
        q.finish();
        db.close();
    }

    void admissionWritesPostRunAndEntryTogether()
    {
        Fixture f;
        const qint64 id = f.add(QStringLiteral("alpha"));
        QVERIFY(id > 0);
        const QString runId = f.queue->find(id)->runId;
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { id }).toString(),
                 QStringLiteral("queued"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { id }).toString(),
            QStringLiteral("owner-A"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT run_no FROM post_runs WHERE run_id=?"), { runId })
                     .toInt(),
                 1);
        QCOMPARE(f.scalar(QStringLiteral("SELECT current_run_id FROM post_info WHERE post_id=?"),
                          { id })
                     .toString(),
                 runId);
        QCOMPARE(f.scalar(QStringLiteral("SELECT group_name FROM post_groups WHERE post_id=?"),
                          { id })
                     .toString(),
                 QStringLiteral("alt.binaries.test"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT tab_number FROM post_queue WHERE post_id=?"),
                          { id })
                     .toInt(),
                 3);
        QVERIFY(
            !f.scalar(QStringLiteral("SELECT options_json FROM post_queue WHERE post_id=?"), { id })
                 .toString()
                 .contains(QStringLiteral("secret-alpha")));
    }

    void aReloadGivesBackTheWholeQueue()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"), true);
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue->move({ c }, 0, f.queue->view()).ok());
        QVERIFY(f.queue->setHeld({ a }, true, f.queue->view()).ok());
        QVERIFY(f.queue->engineBlock(b,
                                     { QStringLiteral("resources"),
                                       { { QStringLiteral("needed"), 42 } } },
                                     Lifecycle::Queued));
        QVERIFY(f.queue->engineActivate(c));
        QVERIFY(f.queue->postNow(b, f.queue->view(), false).errorCode == QStringLiteral("blocked"));
        QVERIFY(f.queue->revalidate(b, f.queue->view()).ok());
        QVERIFY(f.queue->postNow(b, f.queue->view()).ok());

        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QCOMPARE(reloaded.order(), f.queue->order());
        QVERIFY(reloaded.find(a)->held);
        QCOMPARE(reloaded.find(c)->lifecycle, Lifecycle::Posting);
        QCOMPARE(reloaded.find(b)->recipeRevision, f.queue->find(b)->recipeRevision);
        QCOMPARE(reloaded.find(b)->options.job.rarPass, QStringLiteral("secret-b"));
        QCOMPARE(reloaded.find(b)->options.archiverFamily, QStringLiteral("rar"));
        QCOMPARE(reloaded.find(b)->name, QStringLiteral("b"));
        QCOMPARE(reloaded.intent().targetPostId, b);
        QCOMPARE(reloaded.intent().activeRunId, f.queue->find(c)->runId);
        // The order's revision too: a view taken before the reload still
        // matches, one taken from a stale order does not (lot C6.1).
        QCOMPARE(reloaded.view().orderRevision, f.queue->view().orderRevision);
        QVERIFY(reloaded.view().orderRevision > 0);
        const QueueCommandResult moved = reloaded.move({ b }, 1, f.queue->view());
        QVERIFY2(moved.ok(), qPrintable(moved.errorCode));
    }

    void aQueueIsReadBackWholeOrNotAtAll_data()
    {
        QTest::addColumn<QStringList>("broken");
        QTest::newRow("its entries") << QStringList{ QStringLiteral(
            "ALTER TABLE post_artifact_sets RENAME TO broken_sets") };
        QTest::newRow("its orders") << QStringList{ QStringLiteral(
            "ALTER TABLE post_queue_orders RENAME TO broken_orders") };
        QTest::newRow("its intent") << QStringList{ QStringLiteral(
            "ALTER TABLE post_queue_intents RENAME TO broken_intents") };
        // Read, then a row that cannot be fetched: the loop ends early, in error.
        QTest::newRow("a row of its orders") << QStringList{
            QStringLiteral("ALTER TABLE post_queue_orders RENAME TO real_orders"),
            QStringLiteral("CREATE VIEW post_queue_orders AS SELECT queue_id, restore_state, "
                           "order_revision FROM real_orders UNION ALL SELECT queue_id, "
                           "'deferred', json('{') FROM real_orders")
        };
    }

    void aQueueIsReadBackWholeOrNotAtAll()
    {
        QFETCH(QStringList, broken);
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue->move({ b }, 0, f.queue->view()).ok());
        PostQueue loaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(loaded.load());
        QCOMPARE(loaded.order(), (QList<qint64>{ b, a }));
        // One part of it cannot be read: nothing of it is taken.
        for (const QString &statement : broken)
            f.scalar(statement);
        PostQueue fresh(f.adapter.get(), QStringLiteral("queue-A"));
        QString error;
        QVERIFY(!fresh.load(&error));
        QVERIFY2(!error.isEmpty(), "a failed read says why");
        QVERIFY(fresh.order().isEmpty() && !fresh.find(a));
        // Read again over a queue already there: it stays as it was.
        QVERIFY(!loaded.load(&error));
        QCOMPARE(loaded.order(), (QList<qint64>{ b, a }));
        QVERIFY(loaded.find(a) && loaded.find(b));
    }

    void anEntryWhoseRecipeCannotBeReadStaysBlocked()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        f.scalar(QStringLiteral("UPDATE post_queue SET options_json='{\"version\":999}'"));
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QVERIFY(reloaded.find(a));
        QCOMPARE(reloaded.find(a)->blocked.code, QStringLiteral("options_unreadable"));
        // Its options in memory are not its own: neither changed, copied nor
        // tried, and never written over what the history holds.
        for (const auto action : { Action::Edit, Action::Duplicate, Action::Revalidate })
            QCOMPARE(reloaded.capabilityOf(action, a).reason, QStringLiteral("options_unreadable"));
        // Whatever its life cycle (review 223.4).
        QueueEntry ending = *reloaded.find(a);
        ending.lifecycle = Lifecycle::Finalizing;
        for (const auto action : { Action::Duplicate, Action::RetryFinalization })
            QVERIFY(!capability(action, ending).allowed);
        ending.lifecycle = Lifecycle::Recovering;
        QVERIFY(!capability(Action::Revalidate, ending).allowed);
        QVERIFY(!reloaded.setHeld({ a }, true, reloaded.view()).ok());
        QCOMPARE(f.scalar(QStringLiteral("SELECT options_json FROM post_queue")).toString(),
                 QStringLiteral("{\"version\":999}"));
        QCOMPARE(reloaded.order(), QList<qint64>{ a });
    }

    void aSwitchIsCheckedAgainAsTheHistoryHoldsIt_data()
    {
        QTest::addColumn<QString>("change");
        QTest::newRow("target still valid") << QString();
        QTest::newRow("target held behind the queue") << QStringLiteral("held");
        QTest::newRow("target blocked behind the queue") << QStringLiteral("blocked");
        QTest::newRow("intent gone") << QStringLiteral("gone");
        // About another run than the one interrupted: not this switch's (66c.5).
        QTest::newRow("intent of another run") << QStringLiteral("other run");
        // Set aside behind the queue: never sent from the session (69.2).
        QTest::newRow("target set aside behind the queue") << QStringLiteral("deferred");
    }

    //! A "post now" switch is checked again in its own transaction (lot
    //! C6.11): its target goes first only as the history holds it; the run of
    //! the old active ends interrupted with its time either way, the intent
    //! goes; an intent gone writes nothing at all.
    void aSwitchIsCheckedAgainAsTheHistoryHoldsIt()
    {
        QFETCH(QString, change);
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue->engineActivate(a));
        QVERIFY(f.queue->postNow(c, f.queue->view()).ok());
        QVERIFY(f.queue->engineSetIntentSwitching());
        const QString oldRun = f.queue->find(a)->runId;
        if (change == QLatin1String("held"))
            f.scalar(QStringLiteral("UPDATE post_queue SET held=1 WHERE post_id=?"), { c });
        else if (change == QLatin1String("blocked"))
            f.scalar(QStringLiteral("UPDATE post_queue SET blocked_reason='sources_missing' "
                                    "WHERE post_id=?"),
                     { c });
        else if (change == QLatin1String("gone"))
            f.scalar(QStringLiteral("DELETE FROM post_queue_intents"));
        else if (change == QLatin1String("deferred"))
            f.scalar(QStringLiteral("UPDATE post_queue SET restore_state='deferred' WHERE "
                                    "post_id=?"),
                     { c });
        else if (change == QLatin1String("other run"))
            f.scalar(QStringLiteral("UPDATE post_queue_intents SET active_run_id=(SELECT run_id "
                                    "FROM post_queue WHERE post_id=?)"),
                     { b });
        const bool committed = f.queue->engineCommitSwitch(true, 4200);
        if (change == QLatin1String("gone") || change == QLatin1String("other run")) {
            QVERIFY(!committed);
            QCOMPARE(f.queue->find(a)->runId, oldRun);
            QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Posting);
            QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=?"),
                              { a })
                         .toInt(),
                     1);
            return;
        }
        QVERIFY(committed);
        if (change == QLatin1String("deferred")) {
            QCOMPARE(f.queue->find(c)->domain, Domain::Deferred);
            QVERIFY(!f.queue->order().contains(c));
            QCOMPARE(f.queue->order(Domain::Deferred), QList<qint64>{ c });
            QVERIFY(f.queue->headEntry() && f.queue->headEntry()->postId != c);
            return;
        }
        const QList<qint64> expected = change.isEmpty() ? QList<qint64>{ c, a, b }
                                                        : QList<qint64>{ a, c, b };
        QCOMPARE(f.queue->order(), expected);
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QCOMPARE(reloaded.order(), expected);
        QVERIFY(reloaded.intent().isNull());
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE run_id=?"), { oldRun })
                     .toString(),
                 QStringLiteral("interrupted"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT active_ms FROM post_runs WHERE run_id=?"),
                          { oldRun })
                     .toLongLong(),
                 qint64(4200));
        QVERIFY(f.queue->find(a)->runId != oldRun);
        QVERIFY(f.queue->find(a)->transferManifestEngaged);
        // The target as the history holds it, in memory too: never sent, nor
        // written back, from a copy that is no longer true (review 66c.3).
        if (change == QLatin1String("held"))
            QVERIFY(f.queue->find(c)->held);
        else if (change == QLatin1String("blocked"))
            QCOMPARE(f.queue->find(c)->blocked.code, QStringLiteral("sources_missing"));
    }

    //! Entries set aside are read back aside (lot C7a.3): the session keeps
    //! the others in their order.
    void deferredEntriesAreReadBackAside()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue->deferEntries({ b }).ok());
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QCOMPARE(reloaded.order(), (QList<qint64>{ a, c }));
        QCOMPARE(reloaded.order(Domain::Deferred), QList<qint64>{ b });
        QCOMPARE(reloaded.find(b)->domain, Domain::Deferred);
        QCOMPARE(f.scalar(QStringLiteral("SELECT restore_state FROM post_queue WHERE post_id=?"),
                          { b })
                     .toString(),
                 QStringLiteral("deferred"));
    }

    void anInterruptionRenewsTheRunOnce()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString first = f.queue->find(a)->runId;
        QVERIFY(f.queue->engineActivate(a));
        QVERIFY(f.queue->engineInterrupt(a, true, false, true));
        const QString second = f.queue->find(a)->runId;
        QVERIFY(second != first);
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE run_id=?"), { first })
                     .toString(),
                 QStringLiteral("interrupted"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT run_no FROM post_runs WHERE run_id=?"), { second })
                     .toInt(),
                 2);
        QCOMPARE(f.scalar(QStringLiteral("SELECT run_id FROM post_queue WHERE post_id=?"), { a })
                     .toString(),
                 second);
        QCOMPARE(f.scalar(QStringLiteral("SELECT current_run_id FROM post_info WHERE post_id=?"),
                          { a })
                     .toString(),
                 second);
        QCOMPARE(f.scalar(QStringLiteral(
                              "SELECT transfer_manifest_complete FROM post_info WHERE post_id=?"),
                          { a })
                     .toInt(),
                 1);
    }

    void removingANeverStartedPostCancelsIt()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("cancelled"));
        QVERIFY(f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { a }).isNull());
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 0);
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("cancelled"));
    }

    void aResumeQueuesTheSamePostUnderItsNextRun()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue->remove({ a, b }, RemovePolicy::Default, f.queue->view()).ok());
        f.scalar(QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"), { a });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-B' WHERE id=?"), { b });

        PersistedQueueOptions o = makeOptions(QStringLiteral("a"));
        o.job.resumeHistoryPostId = a;
        QVERIFY(f.queue->enqueueExisting(a, o, Origin::Resume).ok());
        const QueueEntry *entry = f.queue->find(a);
        QVERIFY(entry);
        QCOMPARE(entry->runNo, 2);
        QVERIFY(entry->transferManifestEngaged);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=?"), { a })
                     .toInt(),
                 2);
        // The earlier outcome stays until the resume really transfers.
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("partial"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("owner-A"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT current_run_id FROM post_info WHERE post_id=?"),
                          { a })
                     .toString(),
                 entry->runId);
        QCOMPARE(f.queue->enqueueExisting(a, o, Origin::Resume).errorCode,
                 QStringLiteral("already_queued"));
        // Another live session's post is not taken.
        QVERIFY(
            !f.queue->enqueueExisting(b, makeOptions(QStringLiteral("b")), Origin::Resume).ok());
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=?"), { b })
                     .toInt(),
                 1);

        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QVERIFY(reloaded.find(a));
        QCOMPARE(reloaded.find(a)->runId, entry->runId);
    }

    void aFailingTransactionLeavesNothing()
    {
        Fixture f;
        f.add(QStringLiteral("a"));
        const int posts = f.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt();
        QueueTransaction tx;
        QueueEntry fresh;
        fresh.postId = -1;
        fresh.queueId = QStringLiteral("queue-A");
        fresh.options = makeOptions(QStringLiteral("x"));
        fresh.name = QStringLiteral("x");
        QueueEntry ghost = fresh;
        ghost.postId = 9999; // not in the queue: the update fails
        tx.upserts << fresh << ghost;
        QVERIFY(!f.adapter->commit(tx).ok());
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), posts);
    }

    void passwordsFollowStorePasswords()
    {
        Fixture f(false);
        const qint64 a = f.add(QStringLiteral("a"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT rar_pass FROM posts WHERE id=?"), { a }).toString(),
            QString());
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT has_password FROM posts WHERE id=?"), { a }).toInt(),
            1);
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QVERIFY(reloaded.find(a)->options.job.rarPass.isEmpty()); // to enter again, never invented
    }

    void editsAreMirroredUntilTheTransferStarts()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        PersistedQueueOptions o = f.queue->find(a)->options;
        o.job.nzbFilePath = QStringLiteral("/nonexistent/other.nzb");
        o.job.grpList = { QStringLiteral("alt.binaries.x"), QStringLiteral("alt.binaries.y") };
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT nzb_name FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("other"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_groups WHERE post_id=?"), { a })
                     .toInt(),
                 2);
        QVERIFY(f.store->markPostStarted(a));
        o.job.nzbFilePath = QStringLiteral("/nonexistent/third.nzb");
        o.job.keepRar = true;
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT nzb_name FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("other"));
    }

    void aFutureDatabaseIsRefusedUntouched()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("future.sqlite"));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("future"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('version','99')")));
        }
        QSqlDatabase::removeDatabase(QStringLiteral("future"));
        PostHistoryStore store(path, true);
        QString error;
        QVERIFY(!store.initialize(&error));
        QVERIFY(error.contains(QStringLiteral("newer ngPost")));
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                    QStringLiteral("future2"));
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QSqlQuery q(db);
        QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE name='posts'"))
                && q.next());
        QCOMPARE(q.value(0).toInt(), 0); // no DDL ran
        q.finish();
        db.close();
    }

    void artifactSetsAreKeptAcrossReloads()
    {
        Fixture f;
        PersistedQueueOptions o = makeOptions(QStringLiteral("k"), true);
        o.job.keepRar = true;
        const qint64 a = f.queue->submit(o, Origin::Auto).postIds.value(0);
        QVERIFY(f.queue->engineBeginPreparation(
            a,
            { QStringLiteral("gen1"), 1, 0, 0, QStringLiteral("/tmp") }));
        QVERIFY(f.queue->engineRecordPrepared(
            a,
            { QStringLiteral("gen1"), 1, 0, 500, QStringLiteral("/tmp") }));
        o.job.rarName = QStringLiteral("again"); // recipe change: gen1 invalidated, kept by keepRar
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        const QueueEntry *e = reloaded.find(a);
        QVERIFY(e->artifacts.isNull());
        QCOMPARE(e->retainedSets.size(), 1);
        QCOMPARE(e->retainedSets.first().bytes, qint64(500));
        QCOMPARE(e->lastGeneration, 1);
    }

    // --- recoverable preparation (lot C5.1) -------------------------------------------

    void artifactSetsAreRecordedBeforeTheDisk()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        PostHistoryStore::ArtifactSetPlan plan{ QStringLiteral("set-1"),
                                                a,
                                                run,
                                                1,
                                                0,
                                                QStringLiteral("/tmp/root"),
                                                QStringLiteral("/tmp/root/a-1/archives"),
                                                QStringLiteral("/tmp/root/a-1/staging") };
        QString error;
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error));
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error)); // repeated
        const auto set = f.store->artifactSet(QStringLiteral("set-1"));
        QVERIFY(set);
        QCOMPARE(set->state, QStringLiteral("preparing"));
        QCOMPARE(set->toolState, QStringLiteral("idle"));
        QCOMPARE(set->plan.archiveDir, plan.archiveDir);
        QCOMPARE(set->plan.stagingDir, plan.stagingDir);

        PostHistoryStore::ArtifactSetPlan moved = plan;
        moved.archiveDir = QStringLiteral("/elsewhere");
        QVERIFY(!f.store->createArtifactSet(moved, &error)); // its places never change
        QVERIFY(error.startsWith(QStringLiteral("artifact_set_mismatch")));
        PostHistoryStore::ArtifactSetPlan again = plan;
        again.setId = QStringLiteral("set-again");
        QVERIFY(!f.store->createArtifactSet(again, &error)); // generation 1 is taken
        QVERIFY(error.startsWith(QStringLiteral("artifact_set_generation")));
        PostHistoryStore::ArtifactSetPlan stale = plan;
        stale.setId = QStringLiteral("set-stale");
        stale.generation = 2;
        stale.runId = QStringLiteral("not-the-run");
        QVERIFY(!f.store->createArtifactSet(stale, &error));
        QVERIFY(error.startsWith(QStringLiteral("stale_run")));
        f.store->setOwnerId(QStringLiteral("owner-B"));
        PostHistoryStore::ArtifactSetPlan foreign = plan;
        foreign.setId = QStringLiteral("set-foreign");
        foreign.generation = 2;
        QVERIFY(!f.store->createArtifactSet(foreign, &error));
        QVERIFY(error.startsWith(QStringLiteral("not_owner")));
    }

    void aSetIsVerifiedOnlyWithItsCompleteList()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        const ArtifactSetRef ref{ QStringLiteral("set-1"), 1, 0, 0, QStringLiteral("/tmp/root") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        QString error;
        QVERIFY2(f.store->createArtifactSet(
                     { ref.id, a, run, 1, 0, ref.root, QStringLiteral("/tmp/root/archives"), {} },
                     &error),
                 qPrintable(error));
        // The model saying "prepared" is not a proof.
        QVERIFY(f.queue->engineRecordPrepared(a, ref));
        QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("preparing"));

        auto file = [](int sequence, const QString &name, const QString &role, bool publish) {
            return PostHistoryStore::ArtifactRecord{
                sequence,
                QStringLiteral("/tmp/root/archives/") + name,
                1000 + sequence,
                QStringLiteral("2026-11-23T10:00:00Z"),
                QStringLiteral("{\"dev\":1,\"ino\":%1}").arg(sequence + 10),
                role,
                publish,
                QStringLiteral("alt.binaries.test")
            };
        };
        const QList<PostHistoryStore::ArtifactRecord> manifest{
            file(0, QStringLiteral("a.part1.rar"), QStringLiteral("archive"), true),
            file(1, QStringLiteral("a.part2.rar"), QStringLiteral("archive"), true),
            file(2, QStringLiteral("a.par2"), QStringLiteral("par2"), true)
        };
        QVERIFY(!f.store->recordPreparedArtifacts(a, run, ref.id, {}, &error));
        QCOMPARE(error, QStringLiteral("manifest_empty"));
        QVERIFY(!f.store->recordPreparedArtifacts(a,
                                                  run,
                                                  ref.id,
                                                  { manifest[0], manifest[2] },
                                                  &error));
        QCOMPARE(error, QStringLiteral("manifest_sequence")); // a hole: partial
        QVERIFY(!f.store->recordPreparedArtifacts(
            a,
            run,
            ref.id,
            { file(0, QStringLiteral("x"), QStringLiteral("nfo"), false) },
            &error));
        QCOMPARE(error, QStringLiteral("manifest_publishes_nothing"));
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               ref.id,
                                               QStringLiteral("linux_test"),
                                               QStringLiteral("starting"),
                                               {},
                                               &error));
        QVERIFY(!f.store->recordPreparedArtifacts(a, run, ref.id, manifest, &error));
        QVERIFY(error.startsWith(QStringLiteral("tool_not_stopped"))); // a tool may still write
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               ref.id,
                                               {},
                                               QStringLiteral("stopped_verified"),
                                               {},
                                               &error));

        QVERIFY2(f.store->recordPreparedArtifacts(a, run, ref.id, manifest, &error),
                 qPrintable(error));
        const auto set = f.store->artifactSet(ref.id);
        QCOMPARE(set->state, QStringLiteral("verified"));
        QCOMPARE(set->bytes, qint64(1000 + 1001 + 1002));
        QCOMPARE(set->artifacts, manifest);
        QCOMPARE(f.scalar(QStringLiteral("SELECT current_artifact_set_id FROM post_queue WHERE "
                                         "post_id=?"),
                          { a })
                     .toString(),
                 ref.id);
        QVERIFY2(f.store->recordPreparedArtifacts(a, run, ref.id, manifest, &error),
                 qPrintable(error)); // repeated after a lost acknowledgement
        QVERIFY(!f.store->recordPreparedArtifacts(a, run, ref.id, { manifest[0] }, &error));
        QVERIFY(error.startsWith(QStringLiteral("artifact_set_verified")));
        // A later write of the entry neither verifies nor unverifies it.
        QVERIFY(f.queue->setHeld({ a }, true, f.queue->view()).ok());
        QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("verified"));
        QCOMPARE(f.store->artifactSet(ref.id)->bytes, qint64(3003));
    }

    void sourceMovesAreJournaledAndOutliveTheEntry()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString run = f.queue->find(a)->runId;
        const QList<PostHistoryStore::SourceMove> moves{ { 0,
                                                           QStringLiteral("/in/a.mkv"),
                                                           QStringLiteral("/stage/x1"),
                                                           QStringLiteral("{\"ino\":1}"),
                                                           {},
                                                           {},
                                                           {} },
                                                         { 1,
                                                           QStringLiteral("/in/a.nfo"),
                                                           QStringLiteral("/stage/x2"),
                                                           QStringLiteral("{\"ino\":2}"),
                                                           {},
                                                           {},
                                                           {} } };
        QString error;
        QVERIFY2(f.store->planSourceMoves(a, run, {}, moves, &error), qPrintable(error));
        QVERIFY2(f.store->planSourceMoves(a, run, {}, moves, &error), qPrintable(error));
        auto conflicting = moves;
        conflicting[1].stagedPath = QStringLiteral("/stage/other");
        QVERIFY(!f.store->planSourceMoves(a, run, {}, conflicting, &error));
        QVERIFY(error.startsWith(QStringLiteral("source_move_conflict")));
        QVERIFY(!f.store->planSourceMoves(a, run, QStringLiteral("no-such-set"), moves, &error));
        QCOMPARE(f.store->unsettledSourceMoves(a).size(), 2);

        QVERIFY(f.store->resolveSourceMoves(a, run, { 0, 1 }, QStringLiteral("moved"), &error));
        QVERIFY(f.store->resolveSourceMoves(a, run, { 1 }, QStringLiteral("restored"), &error));
        QVERIFY(!f.store->resolveSourceMoves(a, run, { 1 }, QStringLiteral("moved"), &error));
        QVERIFY(error.startsWith(QStringLiteral("source_move_state"))); // restored is settled

        // Reopened, as after a crash: the journal is the same.
        PostHistoryStore reopened(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        reopened.setOwnerId(QStringLiteral("owner-A"));
        const auto unsettled = reopened.unsettledSourceMoves(a);
        QCOMPARE(unsettled.size(), 1);
        QCOMPARE(unsettled.first().sequence, 0);
        QCOMPARE(unsettled.first().state, QStringLiteral("moved"));
        QCOMPARE(unsettled.first().stagedPath, QStringLiteral("/stage/x1"));

        // The entry leaves; its post keeps its owner while a source is away.
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("owner-A"));
        QVERIFY2(f.store->resolveSourceMoves(a, run, { 0 }, QStringLiteral("restored"), &error),
                 qPrintable(error));
        QVERIFY(f.store->unsettledSourceMoves(a).isEmpty());
    }

    void toolSupervisionFollowsItsSteps()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        QString error;
        QVERIFY(f.store->createArtifactSet({ QStringLiteral("set-1"),
                                             a,
                                             run,
                                             1,
                                             0,
                                             QStringLiteral("/r"),
                                             QStringLiteral("/r/a"),
                                             {} },
                                           &error));
        auto step = [&](const QString &capability, const QString &state) {
            return f.store->recordToolSupervision(a,
                                                  run,
                                                  QStringLiteral("set-1"),
                                                  capability,
                                                  state,
                                                  QStringLiteral("{\"pid\":42}"),
                                                  &error);
        };
        QVERIFY(!step({}, QStringLiteral("starting"))); // how it stops comes first
        QCOMPARE(error, QStringLiteral("supervision_missing"));
        QVERIFY(step(QStringLiteral("linux_test"), QStringLiteral("starting")));
        QVERIFY(step({}, QStringLiteral("running")));
        QVERIFY(!step({}, QStringLiteral("idle")));
        QVERIFY(step({}, QStringLiteral("quiescing")));
        QVERIFY(step({}, QStringLiteral("unproven")));
        QVERIFY(!step({}, QStringLiteral("starting"))); // nothing new on an unproven stop
        QVERIFY(step({}, QStringLiteral("stopped_verified")));
        QVERIFY(step({}, QStringLiteral("starting")));
        PostHistoryStore reopened(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        const auto set = reopened.artifactSet(QStringLiteral("set-1"));
        QCOMPARE(set->supervision, QStringLiteral("linux_test"));
        QCOMPARE(set->toolState, QStringLiteral("starting"));
        QCOMPARE(set->toolIdentityJson, QStringLiteral("{\"pid\":42}"));
    }

    void aProofIsRecordedOnlyForItsOwnSupervision()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        QString error;
        QVERIFY(f.store->createArtifactSet({ QStringLiteral("set-x"),
                                             a,
                                             run,
                                             1,
                                             0,
                                             QStringLiteral("/r"),
                                             QStringLiteral("/r/a"),
                                             {} },
                                           &error));
        const QString mine = QStringLiteral("{\"pid\":\"42\",\"nonce\":\"n1\"}");
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               QStringLiteral("set-x"),
                                               QStringLiteral("linux_test"),
                                               QStringLiteral("starting"),
                                               mine,
                                               &error));
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               QStringLiteral("set-x"),
                                               {},
                                               QStringLiteral("running"),
                                               mine,
                                               &error));
        auto state = [&] { return f.store->artifactSet(QStringLiteral("set-x"))->toolState; };
        // Another supervision's proof is not this one's.
        QVERIFY(!f.store->recordToolProof(a,
                                          QStringLiteral("set-x"),
                                          QStringLiteral("{\"pid\":\"7\"}"),
                                          &error));
        QVERIFY2(error.startsWith(QStringLiteral("tool_proof_refused")), qPrintable(error));
        QCOMPARE(state(), QStringLiteral("running"));
        // Nor is it taken under another session, nor without one.
        PostHistoryStore other(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        other.setOwnerId(QStringLiteral("owner-B"));
        QVERIFY(!other.recordToolProof(a, QStringLiteral("set-x"), mine, &error));
        PostHistoryStore nobody(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        QVERIFY(!nobody.recordToolProof(a, QStringLiteral("set-x"), mine, &error));
        QCOMPARE(state(), QStringLiteral("running"));
        // Its own: recorded, and again without harm.
        QVERIFY2(f.store->recordToolProof(a, QStringLiteral("set-x"), mine, &error),
                 qPrintable(error));
        QCOMPARE(state(), QStringLiteral("stopped_verified"));
        QVERIFY(f.store->recordToolProof(a, QStringLiteral("set-x"), mine, &error));
        QCOMPARE(f.store->artifactSetIds(a), QStringList{ QStringLiteral("set-x") });
        // "exited" is never proven, a discarded set never touched again.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET tool_state='exited'"));
        QVERIFY(!f.store->recordToolProof(a, QStringLiteral("set-x"), mine, &error));
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET tool_state='running', "
                                "state='discarded'"));
        QVERIFY(!f.store->recordToolProof(a, QStringLiteral("set-x"), mine, &error));
        QVERIFY(f.store->artifactSetIds(a).isEmpty());
    }

    void anUnsettledJournalKeepsItsPostFromDeletion()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        QString error;
        QVERIFY(f.store->createArtifactSet({ QStringLiteral("set-1"),
                                             a,
                                             run,
                                             1,
                                             0,
                                             QStringLiteral("/r"),
                                             QStringLiteral("/r/a"),
                                             {} },
                                           &error));
        QVERIFY(f.store->planSourceMoves(a,
                                         run,
                                         QStringLiteral("set-1"),
                                         { { 0,
                                             QStringLiteral("/in/a"),
                                             QStringLiteral("/stage/a"),
                                             QStringLiteral("{\"ino\":1}"),
                                             {},
                                             {},
                                             {} } },
                                         &error));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QVERIFY(!f.store->deletePost(a, &error));
        QVERIFY(error.startsWith(QStringLiteral("source_journal_unsettled")));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM posts WHERE id=?"), { a }).toInt(),
                 1);
        QVERIFY(f.store->resolveSourceMoves(a, run, { 0 }, QStringLiteral("restored"), &error));
        QVERIFY2(f.store->deletePost(a, &error), qPrintable(error));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM posts WHERE id=?"), { a }).toInt(),
                 0);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_artifact_sets")).toInt(), 0);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_source_moves")).toInt(), 0);
    }

    void preparationFactsNeedTheirSession()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString run = f.queue->find(a)->runId;
        QString error;
        QVERIFY(f.store->planSourceMoves(a,
                                         run,
                                         {},
                                         { { 0,
                                             QStringLiteral("/in/a"),
                                             QStringLiteral("/stage/a"),
                                             QStringLiteral("{\"ino\":1}"),
                                             {},
                                             {},
                                             {} } },
                                         &error));
        f.store->setOwnerId(QString()); // speaks for no session
        QVERIFY(!f.store->resolveSourceMoves(a, run, { 0 }, QStringLiteral("restored"), &error));
        QVERIFY(error.startsWith(QStringLiteral("not_owner")));
        f.store->setOwnerId(QStringLiteral("owner-B")); // another one
        QVERIFY(!f.store->resolveSourceMoves(a, run, { 0 }, QStringLiteral("restored"), &error));
        QVERIFY(error.startsWith(QStringLiteral("not_owner")));
        QCOMPARE(f.scalar(QStringLiteral("SELECT state FROM post_source_moves")).toString(),
                 QStringLiteral("planned"));
    }

    void aVerifiedSizeOutlivesItsInvalidation()
    {
        Fixture f;
        PersistedQueueOptions o = makeOptions(QStringLiteral("k"), true);
        o.job.keepRar = true;
        const qint64 a = f.queue->submit(o, Origin::Auto).postIds.value(0);
        const QString run = f.queue->find(a)->runId;
        const ArtifactSetRef ref{ QStringLiteral("set-1"), 1, 0, 0, QStringLiteral("/tmp/root") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        QString error;
        QVERIFY(f.store->createArtifactSet(
            { ref.id, a, run, 1, 0, ref.root, QStringLiteral("/tmp/root/archives"), {} },
            &error));
        QVERIFY2(f.store->recordPreparedArtifacts(a,
                                                  run,
                                                  ref.id,
                                                  { { 0,
                                                      QStringLiteral("/tmp/root/archives/k.rar"),
                                                      3003,
                                                      QStringLiteral("2026-11-23T10:00:00Z"),
                                                      QStringLiteral("{\"ino\":7}"),
                                                      QStringLiteral("archive"),
                                                      true,
                                                      {} } },
                                                  &error),
                 qPrintable(error));
        QVERIFY(f.queue->engineRecordPrepared(a, ref)); // the model knows no size
        o.job.rarName = QStringLiteral("again");        // invalidated, kept by keepRar
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("invalidated"));
        QCOMPARE(f.store->artifactSet(ref.id)->bytes, qint64(3003));
        QVERIFY(f.queue->setHeld({ a }, true, f.queue->view()).ok()); // written again
        QCOMPARE(f.store->artifactSet(ref.id)->bytes, qint64(3003));
    }

    void aStaleRecipeIsNeitherPreparedNorVerified()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        const ArtifactSetRef ref{ QStringLiteral("set-1"), 1, 0, 0, QStringLiteral("/r") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        QString error;
        QVERIFY(!f.store->createArtifactSet(
            { ref.id, a, run, 1, 5, ref.root, QStringLiteral("/r/a"), {} },
            &error));
        QVERIFY(error.startsWith(QStringLiteral("recipe_revision")));
        QVERIFY2(f.store->createArtifactSet(
                     { ref.id, a, run, 1, 0, ref.root, QStringLiteral("/r/a"), {} },
                     &error),
                 qPrintable(error));
        // The recipe changes while the set is prepared.
        f.scalar(QStringLiteral("UPDATE post_queue SET recipe_revision=recipe_revision+1"));
        QVERIFY(!f.store->recordPreparedArtifacts(a,
                                                  run,
                                                  ref.id,
                                                  { { 0,
                                                      QStringLiteral("/r/a/a.rar"),
                                                      10,
                                                      QStringLiteral("2026-11-23T10:00:00Z"),
                                                      QStringLiteral("{\"ino\":7}"),
                                                      QStringLiteral("archive"),
                                                      true,
                                                      {} } },
                                                  &error));
        QVERIFY(error.startsWith(QStringLiteral("recipe_revision")));
        QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("preparing"));
    }

    void aReplayedMoveKeepsItsSet()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        QString error;
        for (int generation : { 1, 2 })
            QVERIFY(f.store->createArtifactSet({ QStringLiteral("set-%1").arg(generation),
                                                 a,
                                                 run,
                                                 generation,
                                                 0,
                                                 QStringLiteral("/r"),
                                                 QStringLiteral("/r/%1").arg(generation),
                                                 {} },
                                               &error));
        const QList<PostHistoryStore::SourceMove> move{ { 0,
                                                          QStringLiteral("/in/a"),
                                                          QStringLiteral("/stage/a"),
                                                          QStringLiteral("{\"ino\":1}"),
                                                          {},
                                                          {},
                                                          {} } };
        QVERIFY(f.store->planSourceMoves(a, run, QStringLiteral("set-1"), move, &error));
        QVERIFY(f.store->planSourceMoves(a, run, QStringLiteral("set-1"), move, &error));
        QVERIFY(!f.store->planSourceMoves(a, run, QStringLiteral("set-2"), move, &error));
        QVERIFY(error.startsWith(QStringLiteral("source_move_conflict")));
        QVERIFY(!f.store->planSourceMoves(a, run, {}, move, &error));
        QVERIFY(error.startsWith(QStringLiteral("source_move_conflict")));
    }

    void exitedIsOnlyForAnUnprovableSupervision()
    {
        Fixture f;
        QString error;
        auto prepare = [&](const QString &name, const QString &capability) {
            const qint64 post = f.add(name, true);
            const QString run = f.queue->find(post)->runId;
            const QString set = QStringLiteral("set-") + name;
            bool ok = f.store->createArtifactSet({ set,
                                                   post,
                                                   run,
                                                   1,
                                                   0,
                                                   QStringLiteral("/r"),
                                                   QStringLiteral("/r/") + name
                                                       + QStringLiteral("/archives"),
                                                   {} },
                                                 &error);
            for (const char *state : { "starting", "running" })
                ok = ok
                    && f.store->recordToolSupervision(post,
                                                      run,
                                                      set,
                                                      QLatin1String(state) == "starting"
                                                          ? capability
                                                          : QString(),
                                                      QLatin1String(state),
                                                      {},
                                                      &error);
            return std::make_tuple(ok, post, run, set);
        };
        // Where a stop can be proven, "exited" is never enough.
        const auto [linuxOk,
                    linuxPost,
                    linuxRun,
                    linuxSet] = prepare(QStringLiteral("l"), QStringLiteral("linux_subreaper"));
        QVERIFY2(linuxOk, qPrintable(error));
        QVERIFY(!f.store->recordToolSupervision(linuxPost,
                                                linuxRun,
                                                linuxSet,
                                                {},
                                                QStringLiteral("exited"),
                                                {},
                                                &error));
        QCOMPARE(error, QStringLiteral("exited_needs_unavailable"));

        // macOS: the outputs of a tool that ended on its own may be used...
        const auto [macOk, macPost, macRun, macSet] = prepare(QStringLiteral("m"),
                                                              QStringLiteral("unavailable"));
        QVERIFY2(macOk, qPrintable(error));
        QVERIFY2(f.store->recordToolSupervision(macPost,
                                                macRun,
                                                macSet,
                                                {},
                                                QStringLiteral("exited"),
                                                {},
                                                &error),
                 qPrintable(error));
        QVERIFY2(f.store->recordPreparedArtifacts(macPost,
                                                  macRun,
                                                  macSet,
                                                  { { 0,
                                                      QStringLiteral("/r/m/m.rar"),
                                                      10,
                                                      QStringLiteral("2026-11-23T10:00:00Z"),
                                                      QStringLiteral("{\"ino\":3}"),
                                                      QStringLiteral("archive"),
                                                      true,
                                                      {} } },
                                                  &error),
                 qPrintable(error));
        // ...but nothing is ever renamed back or deleted on that basis, even
        // read again after a restart, manifest recorded.
        PostHistoryStore reopened(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        const auto set = reopened.artifactSet(macSet);
        QCOMPARE(set->state, QStringLiteral("verified"));
        QCOMPARE(set->toolState, QStringLiteral("exited"));
        QVERIFY(!PostHistoryStore::toolStopProven(*set));
        // A proven stop does qualify.
        QVERIFY(f.store->recordToolSupervision(linuxPost,
                                               linuxRun,
                                               linuxSet,
                                               {},
                                               QStringLiteral("stopped_verified"),
                                               {},
                                               &error));
        QVERIFY(PostHistoryStore::toolStopProven(*reopened.artifactSet(linuxSet)));
    }

    void anEarlierC51DatabaseGainsTheExitedState()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("history.sqlite"));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("c51"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value "
                                          "TEXT)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('version', '6')")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE post_artifact_sets (artifact_set_id TEXT PRIMARY KEY NOT NULL, "
                "post_id INTEGER NOT NULL, created_by_run TEXT NOT NULL, generation INTEGER NOT "
                "NULL, recipe_revision INTEGER NOT NULL, state TEXT NOT NULL, retained INTEGER NOT "
                "NULL DEFAULT 0, root TEXT NOT NULL, archive_dir TEXT, staging_dir TEXT, "
                "marker_identity_json TEXT, supervision TEXT, tool_state TEXT NOT NULL DEFAULT "
                "'idle' CHECK(tool_state IN "
                "('idle','starting','running','quiescing','stopped_verified','unproven')), "
                "tool_identity_json TEXT, bytes INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT "
                "NULL, UNIQUE(post_id, generation), UNIQUE(post_id, artifact_set_id))")));
            QVERIFY(q.exec(QStringLiteral(
                "INSERT INTO post_artifact_sets(artifact_set_id, post_id, created_by_run, "
                "generation, recipe_revision, state, root, created_at) VALUES('kept', 1, 'r', 1, "
                "0, 'preparing', '/r', 'now')")));
            QVERIFY(!q.exec(QStringLiteral("UPDATE post_artifact_sets SET tool_state='exited'")));
            q.finish();
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("c51"));
        PostHistoryStore store(path, true);
        QString error;
        QVERIFY2(store.initialize(&error), qPrintable(error));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("c51-check"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM post_artifact_sets")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 1); // its row kept
            QVERIFY2(q.exec(QStringLiteral("UPDATE post_artifact_sets SET tool_state='exited'")),
                     qPrintable(q.lastError().text()));
            QVERIFY(!q.exec(QStringLiteral("UPDATE post_artifact_sets SET tool_state='other'")));
            q.finish();
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("c51-check"));
    }

    void reservationsKeepPlacesApart()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const QString runA = f.queue->find(a)->runId;
        const QString runB = f.queue->find(b)->runId;
        auto ref = [](const QString &role,
                      const QString &key,
                      const QString &scope,
                      const QString &access) {
            PostHistoryStore::PathRef r;
            r.role = role;
            r.key = key;
            r.scope = scope;
            r.access = access;
            return r;
        };
        const auto nzbA = ref(QStringLiteral("nzb"),
                              QStringLiteral("/x/a.nzb"),
                              QStringLiteral("exact"),
                              QStringLiteral("write"));
        QString error;
        QVERIFY2(f.store->reservePaths(a, runA, { nzbA }, &error), qPrintable(error));
        QVERIFY2(f.store->reservePaths(a, runA, { nzbA }, &error), qPrintable(error)); // again
        QCOMPARE(f.store->livePathRefs(a).size(), 3);
        // Another post, or another role, never the same place.
        QVERIFY(!f.store->reservePaths(b, runB, { nzbA }, &error));
        auto asMeta = nzbA;
        asMeta.role = QStringLiteral("metadata");
        QVERIFY(!f.store->reservePaths(b, runB, { asMeta }, &error));
        QVERIFY(!f.store->reservePaths(a, runA, { asMeta }, &error)); // not even its own
        // A folder and what it holds.
        QVERIFY(f.store->reservePaths(a,
                                      runA,
                                      { ref(QStringLiteral("workspace"),
                                            QStringLiteral("/x/w"),
                                            QStringLiteral("tree"),
                                            QStringLiteral("destructive")) },
                                      &error));
        QVERIFY(!f.store->reservePaths(b,
                                       runB,
                                       { ref(QStringLiteral("metadata"),
                                             QStringLiteral("/x/w/i.txt"),
                                             QStringLiteral("exact"),
                                             QStringLiteral("write")) },
                                       &error));
        QVERIFY2(f.store->reservePaths(b,
                                       runB,
                                       { ref(QStringLiteral("metadata"),
                                             QStringLiteral("/x/w2/i.txt"),
                                             QStringLiteral("exact"),
                                             QStringLiteral("write")) },
                                       &error),
                 qPrintable(error)); // a name that only shares a prefix
        // Two reads may overlap; a write under a read may not.
        QVERIFY(f.store->reservePaths(a,
                                      runA,
                                      { ref(QStringLiteral("source"),
                                            QStringLiteral("/x/src"),
                                            QStringLiteral("tree"),
                                            QStringLiteral("read")) },
                                      &error));
        QVERIFY2(f.store->reservePaths(b,
                                       runB,
                                       { ref(QStringLiteral("source"),
                                             QStringLiteral("/x/src/f"),
                                             QStringLiteral("exact"),
                                             QStringLiteral("read")) },
                                       &error),
                 qPrintable(error));
        QVERIFY(!f.store->reservePaths(b,
                                       runB,
                                       { ref(QStringLiteral("nzb"),
                                             QStringLiteral("/x/src/g.nzb"),
                                             QStringLiteral("exact"),
                                             QStringLiteral("write")) },
                                       &error));
        // SQL patterns mean nothing in a key.
        QVERIFY(f.store->reservePaths(a,
                                      runA,
                                      { ref(QStringLiteral("nzb"),
                                            QStringLiteral("/x/100%_a.nzb"),
                                            QStringLiteral("exact"),
                                            QStringLiteral("write")) },
                                      &error));
        QVERIFY2(f.store->reservePaths(b,
                                       runB,
                                       { ref(QStringLiteral("nzb"),
                                             QStringLiteral("/x/100%Xa.nzb"),
                                             QStringLiteral("exact"),
                                             QStringLiteral("write")) },
                                       &error),
                 qPrintable(error));
        // All or none: one conflict and nothing of the call is kept.
        const int before = f.store->livePathRefs(b).size();
        QVERIFY(!f.store->reservePaths(b,
                                       runB,
                                       { ref(QStringLiteral("nzb"),
                                             QStringLiteral("/x/free.nzb"),
                                             QStringLiteral("exact"),
                                             QStringLiteral("write")),
                                         nzbA },
                                       &error));
        QCOMPARE(f.store->livePathRefs(b).size(), before);
        // Two names of one existing file, as a hard link gives.
        NativeFileIdentity file;
        file.device = 7;
        file.file = 42;
        auto linkA = ref(QStringLiteral("source"),
                         QStringLiteral("/x/one"),
                         QStringLiteral("exact"),
                         QStringLiteral("destructive"));
        linkA.identityJson = file.toJson();
        auto linkB = ref(QStringLiteral("source"),
                         QStringLiteral("/y/other"),
                         QStringLiteral("exact"),
                         QStringLiteral("read"));
        linkB.identityJson = file.toJson();
        QVERIFY(f.store->reservePaths(a, runA, { linkA }, &error));
        QVERIFY(!f.store->reservePaths(b, runB, { linkB }, &error));
        // A refusal is told by what happened, never by the words of a path.
        auto locked = ref(QStringLiteral("nzb"),
                          QStringLiteral("/x/database is locked.nzb"),
                          QStringLiteral("exact"),
                          QStringLiteral("write"));
        QVERIFY(f.store->reservePaths(a, runA, { locked }, &error));
        QVERIFY(!f.store->reservePaths(b, runB, { locked }, &error));
        QVERIFY2(error.startsWith(QStringLiteral("path_reserved")), qPrintable(error));
        // Released once its work is over: the place is free again; a set's
        // folder only goes with its set.
        QVERIFY2(f.store->releasePaths(a, &error), qPrintable(error));
        QCOMPARE(f.store->livePathRefs(a).size(), 1);
        QCOMPARE(f.store->livePathRefs(a).value(0).role, QStringLiteral("workspace"));
        QVERIFY2(f.store->reservePaths(b, runB, { nzbA }, &error), qPrintable(error));
    }

    void aReplayMayAddTheIdentityButNeverChangeIt()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        PostHistoryStore::PathRef nzb;
        nzb.role = QStringLiteral("nzb");
        nzb.key = QStringLiteral("/x/a.nzb");
        nzb.scope = QStringLiteral("exact");
        nzb.access = QStringLiteral("write");
        const QString runA = f.queue->find(a)->runId;
        QString error;
        QVERIFY(f.store->reservePaths(a, runA, { nzb }, &error)); // nothing there yet
        NativeFileIdentity written;
        written.device = 3;
        written.file = 9;
        auto known = nzb;
        known.identityJson = written.toJson();
        QVERIFY2(f.store->reservePaths(a, runA, { known }, &error), qPrintable(error));
        QCOMPARE(identityOf(*f.store, a, nzb.key), written.toJson());
        // Its other name, a hard link, is now seen.
        auto link = nzb;
        link.key = QStringLiteral("/y/b.nzb");
        link.identityJson = written.toJson();
        QVERIFY(!f.store->reservePaths(b, f.queue->find(b)->runId, { link }, &error));
        // Another file at that place is not taken for it; no identity changes nothing.
        NativeFileIdentity replaced = written;
        replaced.file = 10;
        auto other = nzb;
        other.identityJson = replaced.toJson();
        QVERIFY(!f.store->reservePaths(a, runA, { other }, &error));
        QVERIFY2(error.startsWith(QStringLiteral("path_identity_changed")), qPrintable(error));
        QVERIFY(f.store->reservePaths(a, runA, { nzb, nzb }, &error));
        QCOMPARE(f.store->livePathRefs(a).size(), 3);
        QCOMPARE(identityOf(*f.store, a, nzb.key), written.toJson());
        // Given twice in one call: the identity one of them carries is kept...
        NativeFileIdentity next;
        next.device = 3;
        next.file = 11;
        auto bare = nzb;
        bare.key = QStringLiteral("/x/c.nzb");
        auto carried = bare;
        carried.identityJson = next.toJson();
        QVERIFY2(f.store->reservePaths(a, runA, { bare, carried }, &error), qPrintable(error));
        QCOMPARE(identityOf(*f.store, a, bare.key), next.toJson());
        auto nextLink = link;
        nextLink.identityJson = next.toJson();
        QVERIFY(!f.store->reservePaths(b, f.queue->find(b)->runId, { nextLink }, &error));
        // ...and two files for one place are refused, nothing of the call kept.
        auto twice = bare;
        twice.key = QStringLiteral("/x/d.nzb");
        twice.identityJson = written.toJson();
        auto twiceElse = twice;
        twiceElse.identityJson = replaced.toJson();
        QVERIFY(!f.store->reservePaths(a, runA, { twice, twiceElse }, &error));
        QVERIFY2(error.startsWith(QStringLiteral("path_identity_changed")), qPrintable(error));
        QCOMPARE(f.store->livePathRefs(a).size(), 4);
    }

    void aHeldDatabaseIsWaitedForThenGivenUp()
    {
        struct BusyTimeoutReset
        {
            ~BusyTimeoutReset() { PostHistoryStore::resetBusyTimeoutForTest(); }
        } reset;
        PostHistoryStore::setBusyTimeoutForTest(100);
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString runA = f.queue->find(a)->runId;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        // Another writer holding the database for @p ms.
        auto holdFor = [db](int ms, std::promise<bool> *held) {
            const QString name = QStringLiteral("holder-%1").arg(ms);
            {
                QSqlDatabase c = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                c.setDatabaseName(db);
                held->set_value(c.open() && QSqlQuery(c).exec(QStringLiteral("BEGIN IMMEDIATE")));
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                QSqlQuery(c).exec(QStringLiteral("COMMIT"));
            }
            QSqlDatabase::removeDatabase(name);
        };
        PostHistoryStore::PathRef nzb;
        nzb.role = QStringLiteral("nzb");
        nzb.key = QStringLiteral("/x/held.nzb");
        nzb.scope = QStringLiteral("exact");
        nzb.access = QStringLiteral("write");
        QString error;
        {
            std::promise<bool> held;
            std::thread holder(holdFor, 300, &held); // longer than one busy_timeout
            const bool holding = held.get_future().get();
            const bool reserved = f.store->reservePaths(a, runA, { nzb }, &error);
            holder.join();
            QVERIFY(holding);
            QVERIFY2(reserved, qPrintable(error));
        }
        nzb.key = QStringLiteral("/x/never.nzb");
        {
            std::promise<bool> held;
            std::thread holder(holdFor, 3000, &held); // longer than every attempt
            const bool holding = held.get_future().get();
            const bool reserved = f.store->reservePaths(a, runA, { nzb }, &error);
            holder.join();
            QVERIFY(holding);
            QVERIFY(!reserved);
            QVERIFY2(error.startsWith(QStringLiteral("database_busy")), qPrintable(error));
        }
        QCOMPARE(f.store->livePathRefs(a).size(), 3);
    }

    void aCommitRefusedForContentionIsTriedAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString runA = f.queue->find(a)->runId;
        PostHistoryStore::PathRef nzb;
        nzb.role = QStringLiteral("nzb");
        nzb.key = QStringLiteral("/x/commit.nzb");
        nzb.scope = QStringLiteral("exact");
        nzb.access = QStringLiteral("write");
        QString error;
        qputenv("NGPOST_TEST_PATH_COMMIT_BUSY", "2");
        const bool second = f.store->reservePaths(a, runA, { nzb }, &error);
        qputenv("NGPOST_TEST_PATH_COMMIT_BUSY", "99");
        nzb.key = QStringLiteral("/x/lost.nzb");
        const bool never = f.store->reservePaths(a, runA, { nzb }, &error);
        qunsetenv("NGPOST_TEST_PATH_COMMIT_BUSY");
        QVERIFY(second);
        QVERIFY(!never);
        QVERIFY2(error.startsWith(QStringLiteral("database_busy")), qPrintable(error));
        QCOMPARE(f.store->livePathRefs(a).size(), 3); // nothing of the lost one kept
    }

    void twoAdmissionsOfOnePlaceGetTwoPlaces()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("same"));
        PersistedQueueOptions o = makeOptions(QStringLiteral("same"));
        const QueueCommandResult second = f.queue->submit(o, Origin::Quick, 0);
        QVERIFY2(second.ok(), qPrintable(second.message));
        const qint64 b = second.postIds.value(0);
        QVERIFY(f.queue->find(a) && f.queue->find(b));
        const QString asked = makeOptions(QStringLiteral("same")).job.nzbFilePath;
        const QString renamed = QStringLiteral("/nonexistent/ngpost-queue-tests/same_1.nzb");
        QCOMPARE(f.queue->find(a)->options.job.nzbFilePath, asked);
        QCOMPARE(f.queue->find(b)->options.job.nzbFilePath, renamed);
        QCOMPARE(f.queue->find(b)->name, QStringLiteral("same_1"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT nzb_path FROM posts WHERE id=?"), { b }).toString(),
            renamed);
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT nzb_name FROM posts WHERE id=?"), { b }).toString(),
            QStringLiteral("same_1"));
        // What is restored is the place chosen, not the one asked.
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        QVERIFY(reloaded.load());
        QVERIFY(reloaded.find(b));
        QCOMPARE(reloaded.find(b)->options.job.nzbFilePath, renamed);
        QCOMPARE(f.store->livePathRefs(b).size(), 2);
        QCOMPARE(f.store->livePathRefs(b).value(0).role, QStringLiteral("nzb"));
    }

    void whatIsOnDiskIsNeverADestinationUnlessOverwriting()
    {
        Fixture f;
        QTemporaryDir out;
        auto touch = [&out](const QString &name) {
            QFile file(out.filePath(name));
            return file.open(QIODevice::WriteOnly);
        };
        QVERIFY(touch(QStringLiteral("x.nzb")));
        QVERIFY(touch(QStringLiteral("y.nzb")));
        QVERIFY(touch(QStringLiteral("z.nfo")));
        auto submit = [&f, &out](const QString &name, bool overwrite, bool nfo) {
            PersistedQueueOptions o = makeOptions(name);
            o.job.nzbFilePath = out.filePath(name + QStringLiteral(".nzb"));
            o.job.overwriteNzb = overwrite;
            o.job.copyNfoWithNzb = nfo;
            const qint64 id = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
            return f.queue->find(id) ? f.queue->find(id)->options.job.nzbFilePath : QString();
        };
        QCOMPARE(submit(QStringLiteral("x"), false, false),
                 out.filePath(QStringLiteral("x_1.nzb")));
        QCOMPARE(submit(QStringLiteral("y"), true, false), out.filePath(QStringLiteral("y.nzb")));
        // The NFO copied next to it counts as much as the NZB.
        QCOMPARE(submit(QStringLiteral("z"), false, true), out.filePath(QStringLiteral("z_1.nzb")));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE role="
                                         "'metadata' AND released_at IS NULL AND path_key=?"),
                          { *pathkey::of(out.filePath(QStringLiteral("z_1.nfo"))) })
                     .toInt(),
                 1);
        // Overwriting never takes another post's place.
        QCOMPARE(submit(QStringLiteral("y"), true, false), out.filePath(QStringLiteral("y_1.nzb")));
    }

    void aRelativeDestinationIsKeptAbsolute()
    {
        Fixture f;
        QTemporaryDir other;
        const QString before = QDir::currentPath();
        PersistedQueueOptions o = makeOptions(QStringLiteral("rel"));
        o.job.nzbFilePath = QStringLiteral("rel-out/post.nzb");
        const QueueCommandResult admitted = f.queue->submit(o, Origin::Quick, 0);
        QVERIFY2(admitted.ok(), qPrintable(admitted.message));
        const qint64 id = admitted.postIds.value(0);
        QVERIFY(f.queue->find(id));
        const QString kept = before + QStringLiteral("/rel-out/post.nzb");
        QCOMPARE(f.queue->find(id)->options.job.nzbFilePath, kept);
        // Restored from another current folder, it still names the place reserved.
        QVERIFY(QDir::setCurrent(other.path()));
        PostQueue reloaded(f.adapter.get(), QStringLiteral("queue-A"));
        const bool loaded = reloaded.load();
        QDir::setCurrent(before);
        QVERIFY(loaded && reloaded.find(id));
        QCOMPARE(reloaded.find(id)->options.job.nzbFilePath, kept);
        QCOMPARE(f.store->livePathRefs(id).value(0).key, *pathkey::of(kept));
    }

    void aSuffixReadsNothingOfThePathAsAPattern()
    {
        Fixture f;
        QTemporaryDir out;
        QVERIFY(QDir(out.path()).mkpath(QStringLiteral("%3")));
        const QString taken = out.filePath(QStringLiteral("%3/post%3.nzb"));
        QFile file(taken);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        PersistedQueueOptions o = makeOptions(QStringLiteral("pct"));
        o.job.nzbFilePath = taken;
        o.job.overwriteNzb = false;
        const qint64 id = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(id));
        QCOMPARE(f.queue->find(id)->options.job.nzbFilePath,
                 out.filePath(QStringLiteral("%3/post%3_1.nzb")));
    }

    void aDanglingLinkThereOnlyMakesThePlaceTaken()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        Fixture f;
        QTemporaryDir out;
        QVERIFY(QFile::link(out.filePath(QStringLiteral("nowhere")),
                            out.filePath(QStringLiteral("d.nzb"))));
        QVERIFY(QFile::link(out.filePath(QStringLiteral("nowhere")),
                            out.filePath(QStringLiteral("e.nfo"))));
        auto submit = [&f, &out](const QString &name, bool overwrite) {
            PersistedQueueOptions o = makeOptions(name);
            o.job.nzbFilePath = out.filePath(name + QStringLiteral(".nzb"));
            o.job.overwriteNzb = overwrite;
            o.job.copyNfoWithNzb = true;
            const QueueCommandResult r = f.queue->submit(o, Origin::Quick, 0);
            const QueueEntry *entry = f.queue->find(r.postIds.value(0));
            return entry ? entry->options.job.nzbFilePath : r.message;
        };
        QCOMPARE(submit(QStringLiteral("d"), false), out.filePath(QStringLiteral("d_1.nzb")));
        // Overwriting: a link there is an entry like another, replaced.
        QCOMPARE(submit(QStringLiteral("e"), true), out.filePath(QStringLiteral("e.nzb")));
        // A folder that cannot be told stops the choice.
        QVERIFY(QFile::link(out.filePath(QStringLiteral("nowhere")),
                            out.filePath(QStringLiteral("gone"))));
        PersistedQueueOptions o = makeOptions(QStringLiteral("g"));
        o.job.nzbFilePath = out.filePath(QStringLiteral("gone/g.nzb"));
        const QueueCommandResult refused = f.queue->submit(o, Origin::Quick, 0);
        QVERIFY(!refused.ok());
        QVERIFY2(refused.message.contains(QStringLiteral("path_unresolved")),
                 qPrintable(refused.message));
#endif
    }

    void aLinkAtTheDestinationIsThePlaceTaken()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        Fixture f;
        QTemporaryDir out;
        QVERIFY(QDir(out.path()).mkpath(QStringLiteral("other")));
        QFile target(out.filePath(QStringLiteral("other/target.nzb")));
        QVERIFY(target.open(QIODevice::WriteOnly));
        target.close();
        QVERIFY(QFile::link(out.filePath(QStringLiteral("other/target.nzb")),
                            out.filePath(QStringLiteral("post.nzb"))));
        auto submit = [&f](const QString &path) {
            PersistedQueueOptions o = makeOptions(QStringLiteral("l"));
            o.job.nzbFilePath = path;
            o.job.overwriteNzb = true;
            const qint64 id = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
            return f.queue->find(id) ? f.queue->find(id)->options.job.nzbFilePath : QString();
        };
        // The link itself is what the first post replaces: a second one asking
        // for it gets another name...
        QCOMPARE(submit(out.filePath(QStringLiteral("post.nzb"))),
                 out.filePath(QStringLiteral("post.nzb")));
        QCOMPARE(submit(out.filePath(QStringLiteral("post.nzb"))),
                 out.filePath(QStringLiteral("post_1.nzb")));
        // ...while the file it leads to is another place, never touched by it.
        QCOMPARE(submit(out.filePath(QStringLiteral("other/target.nzb"))),
                 out.filePath(QStringLiteral("other/target.nzb")));
#endif
    }

    //! The live references of @p post with @p role, as "scope/access key".
    static QStringList placesOf(PostHistoryStore &store, qint64 post, const QString &role)
    {
        QStringList places;
        const auto refs = store.livePathRefs(post);
        for (const PostHistoryStore::PathRef &ref : refs)
            if (ref.role == role)
                places << ref.scope + QLatin1Char('/') + ref.access + QLatin1Char(' ') + ref.key;
        return places;
    }

    void sourcesAreReservedWithTheirPost()
    {
        Fixture f;
        QTemporaryDir root;
        QVERIFY(QDir(root.path()).mkpath(QStringLiteral("show")));
        const QString show = root.filePath(QStringLiteral("show"));
        auto submit = [&f, &show](const QString &name, const QString &nzb, bool deleted) {
            PersistedQueueOptions o = makeOptions(name);
            o.sources.clear();
            PersistedSource folder;
            folder.path = show;
            folder.isDir = true;
            o.sources << folder;
            o.job.nzbFilePath = nzb;
            o.job.delFilesAfterPost = deleted;
            return f.queue->submit(o, Origin::Quick, 0);
        };
        const QueueCommandResult a = submit(QStringLiteral("a"),
                                            root.filePath(QStringLiteral("a.nzb")),
                                            false);
        QVERIFY2(a.ok(), qPrintable(a.message));
        const QString key = *pathkey::of(show);
        QCOMPARE(placesOf(*f.store, a.postIds.value(0), QStringLiteral("source")),
                 QStringList{ QStringLiteral("tree/read ") + key });
        // Read by two: fine. Deleted by one of them: not while the other reads it.
        QVERIFY(submit(QStringLiteral("b"), root.filePath(QStringLiteral("b.nzb")), false).ok());
        const QueueCommandResult deleting = submit(QStringLiteral("c"),
                                                   root.filePath(QStringLiteral("c.nzb")),
                                                   true);
        QVERIFY(!deleting.ok());
        QVERIFY2(deleting.message.contains(QStringLiteral("path_reserved")),
                 qPrintable(deleting.message));
        // Nothing written inside a folder a post reads, not even by that post:
        // refused at once, no suffix tried.
        const QueueCommandResult inside = submit(QStringLiteral("d"),
                                                 show + QStringLiteral("/d.nzb"),
                                                 false);
        QVERIFY(!inside.ok());
        QVERIFY2(inside.message.contains(QStringLiteral("path_reserved")),
                 qPrintable(inside.message));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM posts")).toInt(), 2);
    }

    void sourcesARunRenamesOrDeletesAreItsAlone()
    {
        Fixture f;
        PersistedQueueOptions o = makeOptions(QStringLiteral("hidden"), true);
        o.job.obfuscateFileName = true;
        const qint64 a = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(a));
        const QStringList places = placesOf(*f.store, a, QStringLiteral("source"));
        QCOMPARE(places.size(), 1);
        QVERIFY2(places.first().startsWith(QStringLiteral("exact/destructive ")),
                 qPrintable(places.first()));
        // Another post reading it waits for nothing: it is refused.
        QVERIFY(!f.queue->submit(makeOptions(QStringLiteral("hidden")), Origin::Quick, 0).ok());
        // Left the queue, its sources go with it.
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QVERIFY(placesOf(*f.store, a, QStringLiteral("source")).isEmpty());
        QVERIFY(f.queue->submit(makeOptions(QStringLiteral("hidden")), Origin::Quick, 0).ok());
    }

    void editedSourcesAreReservedAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        PersistedQueueOptions o = f.queue->find(a)->options;
        o.sources.first().path = QStringLiteral("/nonexistent/ngpost-queue-tests/other.bin");
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("source")),
                 QStringList{
                     QStringLiteral("exact/read ")
                     + *pathkey::of(QStringLiteral("/nonexistent/ngpost-queue-tests/other.bin")) });
    }

    void aWorkspaceGoesOnlyWithItsSet()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        const QString setDir = root.filePath(QStringLiteral("a-1"));
        PostHistoryStore::ArtifactSetPlan plan{ QStringLiteral("set-1"),
                                                a,
                                                run,
                                                1,
                                                0,
                                                root.path(),
                                                setDir + QStringLiteral("/archives"),
                                                setDir + QStringLiteral("/staging") };
        QString error;
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error));
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error)); // replayed
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("workspace")),
                 QStringList{ QStringLiteral("tree/destructive ") + *pathkey::of(setDir) });
        // Nobody's output inside it.
        PersistedQueueOptions inside = makeOptions(QStringLiteral("b"));
        inside.job.nzbFilePath = setDir + QStringLiteral("/archives/b.nzb");
        QVERIFY(!f.queue->submit(inside, Origin::Quick, 0).ok());
        // Neither a release of the post nor its leaving the queue lets it go.
        QVERIFY(f.store->releasePaths(a, &error));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("workspace")).size(), 1);
        // Its set discarded, its folder gone with it.
        QVERIFY2(f.store->discardArtifactSet(a, QStringLiteral("set-1"), &error),
                 qPrintable(error));
        QVERIFY(placesOf(*f.store, a, QStringLiteral("workspace")).isEmpty());
        QCOMPARE(f.store->artifactSet(QStringLiteral("set-1"))->state, QStringLiteral("discarded"));
        QVERIFY(f.queue->submit(inside, Origin::Quick, 0).ok());
        // Another session never discards what is not its own.
        const qint64 c = f.add(QStringLiteral("c"), true);
        PostHistoryStore::ArtifactSetPlan other{ QStringLiteral("set-c"),
                                                 c,
                                                 f.queue->find(c)->runId,
                                                 1,
                                                 0,
                                                 root.path(),
                                                 root.filePath(QStringLiteral("c-1/archives")),
                                                 {} };
        QVERIFY2(f.store->createArtifactSet(other, &error), qPrintable(error));
        f.store->setOwnerId(QStringLiteral("owner-B"));
        QVERIFY(!f.store->discardArtifactSet(c, QStringLiteral("set-c"), &error));
        f.store->setOwnerId(QStringLiteral("owner-A"));
        QCOMPARE(placesOf(*f.store, c, QStringLiteral("workspace")).size(), 1);
    }

    void sourcesAKeptSetPostsStayReserved()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("par2only"), false);
        const QString run = f.queue->find(a)->runId;
        PostHistoryStore::ArtifactSetPlan plan{ QStringLiteral("set-p"),
                                                a,
                                                run,
                                                1,
                                                0,
                                                root.path(),
                                                root.filePath(QStringLiteral("p-1/archives")),
                                                {} };
        QString error;
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error));
        // A PAR2 alone: the set posts the original itself.
        f.scalar(QStringLiteral("INSERT INTO post_run_artifacts(artifact_set_id, sequence, path, "
                                "size, mtime, native_identity_json, role, publish) VALUES(?, 0, "
                                "?, 1, 'now', '{}', 'source', 1)"),
                 { QStringLiteral("set-p"),
                   makeOptions(QStringLiteral("par2only")).sources.first().path });
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        // Out of the queue and of any session, its source is still posted by the kept set.
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("source")).size(), 1);
        QVERIFY(placesOf(*f.store, a, QStringLiteral("nzb")).isEmpty());
        QVERIFY2(f.store->discardArtifactSet(a, QStringLiteral("set-p"), &error),
                 qPrintable(error));
        QVERIFY(placesOf(*f.store, a, QStringLiteral("source")).isEmpty());
        QVERIFY(placesOf(*f.store, a, QStringLiteral("workspace")).isEmpty());
    }

    void anEditThatWillDeleteASourceIsCheckedAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("shared"));
        const qint64 b = f.add(QStringLiteral("shared")); // the same source, read by both
        PersistedQueueOptions o = f.queue->find(b)->options;
        o.job.delFilesAfterPost = true;
        const QueueCommandResult edited = f.queue->edit(b, o, f.queue->view());
        QVERIFY(!edited.ok());
        QVERIFY2(edited.message.contains(QStringLiteral("path_reserved")),
                 qPrintable(edited.message));
        QVERIFY(placesOf(*f.store, b, QStringLiteral("source"))
                    .first()
                    .startsWith(QStringLiteral("exact/read ")));
        // Alone, it may.
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QVERIFY(f.queue->edit(b, o, f.queue->view()).ok());
        QVERIFY(placesOf(*f.store, b, QStringLiteral("source"))
                    .first()
                    .startsWith(QStringLiteral("exact/destructive ")));
    }

    void aDeletedLinkIsProtectedAsWhatIsDeleted()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        Fixture f;
        QTemporaryDir root;
        QFile target(root.filePath(QStringLiteral("target.bin")));
        QVERIFY(target.open(QIODevice::WriteOnly));
        target.close();
        QVERIFY(QFile::link(root.filePath(QStringLiteral("target.bin")),
                            root.filePath(QStringLiteral("link.bin"))));
        PersistedQueueOptions o = makeOptions(QStringLiteral("linked"));
        o.sources.first().path = root.filePath(QStringLiteral("link.bin"));
        o.job.delFilesAfterPost = true;
        const qint64 a = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(a));
        const QStringList places = placesOf(*f.store, a, QStringLiteral("source"));
        QVERIFY2(places.contains(QStringLiteral("exact/destructive ")
                                 + *pathkey::of(root.filePath(QStringLiteral("link.bin")),
                                                nullptr,
                                                pathkey::Last::Entry)),
                 qPrintable(places.join(QLatin1Char(','))));
        // An output over that link, overwriting allowed: never.
        PersistedQueueOptions over = makeOptions(QStringLiteral("over"));
        over.job.nzbFilePath = root.filePath(QStringLiteral("link.bin"));
        over.job.overwriteNzb = true;
        QVERIFY(f.queue->find(f.queue->submit(over, Origin::Quick, 0).postIds.value(0))
                    ->options.job.nzbFilePath
                != root.filePath(QStringLiteral("link.bin")));
#endif
    }

    //! A folder of two files, one in a sub-folder, plus a link where links exist.
    static QString makeShow(const QTemporaryDir &root)
    {
        const QString show = root.filePath(QStringLiteral("show"));
        if (!QDir(show).mkpath(QStringLiteral("sub")))
            return {};
        for (const QString &name : { QStringLiteral("a.bin"), QStringLiteral("sub/b.bin") }) {
            QFile file(show + QLatin1Char('/') + name);
            if (!file.open(QIODevice::WriteOnly) || file.write("data") != 4)
                return {};
        }
#ifndef Q_OS_WIN
        if (!QFile::link(root.filePath(QStringLiteral("show/a.bin")),
                         show + QStringLiteral("/link.bin")))
            return {};
#endif
        return show;
    }

    static QStringList listed(PostHistoryStore &store, qint64 post, const QString &under)
    {
        QStringList entries;
        QString error;
        const auto inventory = store.sourceInventory(post, &error);
        for (const PostHistoryStore::InventoryEntry &entry : inventory)
            entries << QStringLiteral("%1<%2 %3%4")
                           .arg(entry.sequence)
                           .arg(entry.parent)
                           .arg(entry.path.mid(under.size()))
                           .arg(entry.isDir ? QStringLiteral("/") : QString());
        return entries;
    }

    void aDeletingPostListsWhatItMayDelete()
    {
        Fixture f;
        QTemporaryDir root;
        const QString show = makeShow(root);
        QVERIFY(!show.isEmpty());
        auto submit = [&f, &show](const QString &name, bool deleted) {
            PersistedQueueOptions o = makeOptions(name);
            o.sources.clear();
            PersistedSource folder;
            folder.path = show;
            folder.isDir = true;
            o.sources << folder;
            o.job.delFilesAfterPost = deleted;
            return f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        };
        const qint64 reading = submit(QStringLiteral("reading"), false);
        QVERIFY(f.queue->find(reading));
        // Deletes nothing, but lists the folder it reads, to tell it changed
        // before a new preparation (lot C6.4).
        QVERIFY(!listed(*f.store, reading, show).isEmpty());
        QVERIFY(f.queue->remove({ reading }, RemovePolicy::Default, f.queue->view()).ok());
        const qint64 deleting = submit(QStringLiteral("deleting"), true);
        QVERIFY(f.queue->find(deleting));
        // Each file and folder as it is, the link left out: never deleted.
        QCOMPARE(listed(*f.store, deleting, show),
                 (QStringList{ QStringLiteral("0<-1 /"),
                               QStringLiteral("1<0 /a.bin"),
                               QStringLiteral("2<0 /sub/"),
                               QStringLiteral("3<2 /sub/b.bin") }));
        QString error;
        const auto inventory = f.store->sourceInventory(deleting, &error);
        const auto file = NativeFileIdentity::fromJson(inventory.at(1).identityJson);
        QVERIFY(file && file->unchanged(*NativeFileIdentity::of(show + QStringLiteral("/a.bin"))));
        // Out of the history, it goes with its post.
        QVERIFY(f.queue->remove({ deleting }, RemovePolicy::Default, f.queue->view()).ok());
        QVERIFY2(f.store->deletePost(deleting, &error), qPrintable(error));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_source_inventory WHERE "
                                         "post_id=?"),
                          { deleting })
                     .toInt(),
                 0);
    }

    void anEditListsTheSourcesAgain()
    {
        Fixture f;
        QTemporaryDir root;
        const QString show = makeShow(root);
        QVERIFY(!show.isEmpty());
        // Archived under obfuscated names, its sources renamed already: asking
        // for their deletion only then still lists them.
        PersistedQueueOptions o = makeOptions(QStringLiteral("edited"), true);
        o.job.obfuscateFileName = true;
        o.sources.first().path = show + QStringLiteral("/a.bin");
        const qint64 a = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(a));
        QVERIFY(listed(*f.store, a, show).isEmpty());
        o = f.queue->find(a)->options;
        o.job.delFilesAfterPost = true;
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(listed(*f.store, a, show), QStringList{ QStringLiteral("0<-1 /a.bin") });
        o.sources.first().path = show + QStringLiteral("/sub/b.bin");
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(listed(*f.store, a, show), QStringList{ QStringLiteral("0<-1 /sub/b.bin") });
        o.job.delFilesAfterPost = false;
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QVERIFY(listed(*f.store, a, show).isEmpty());

        // A folder's stays the one of its admission once its deletion is taken
        // back: what was added there since would go with the post (review 262.2).
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        o = makeOptions(QStringLiteral("folder"), true);
        o.sources.first().path = show;
        o.sources.first().isDir = true;
        o.job.delFilesAfterPost = true;
        const qint64 b = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(b));
        const QStringList admitted = listed(*f.store, b, show);
        QVERIFY(!admitted.isEmpty());
        QFile added(show + QStringLiteral("/added.bin"));
        QVERIFY(added.open(QIODevice::WriteOnly));
        QVERIFY(f.queue->keepSources());
        QCOMPARE(listed(*f.store, b, show), admitted);
    }

    void sourcesAreInUseUntilTheirToolIsProvenStopped()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const QString run = f.queue->find(a)->runId;
        QString error;
        bool inUse = true;
        QVERIFY2(f.store->sourcesInUse(a, QStringLiteral("set-u"), &inUse, &error),
                 qPrintable(error));
        QVERIFY(!inUse);
        QVERIFY(f.store->createArtifactSet({ QStringLiteral("set-u"),
                                             a,
                                             run,
                                             1,
                                             0,
                                             QStringLiteral("/r"),
                                             QStringLiteral("/r/a"),
                                             {} },
                                           &error));
        auto step = [&](const QString &capability, const QString &state) {
            return f.store->recordToolSupervision(a,
                                                  run,
                                                  QStringLiteral("set-u"),
                                                  capability,
                                                  state,
                                                  {},
                                                  &error);
        };
        QVERIFY(step(QStringLiteral("linux_test"), QStringLiteral("starting")));
        QVERIFY(step({}, QStringLiteral("running")));
        QVERIFY(f.store->sourcesInUse(a, QStringLiteral("set-u"), &inUse, &error) && inUse);
        QVERIFY(step({}, QStringLiteral("quiescing")));
        QVERIFY(step({}, QStringLiteral("unproven")));
        QVERIFY(f.store->sourcesInUse(a, QStringLiteral("set-u"), &inUse, &error) && inUse);
        QVERIFY(step({}, QStringLiteral("stopped_verified")));
        QVERIFY(f.store->sourcesInUse(a, QStringLiteral("set-u"), &inUse, &error) && !inUse);
    }

    void onlyTheSetPostedWholeNeedsItsOriginalsNoMore()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("par2only"), false);
        const QString run = f.queue->find(a)->runId;
        QString error;
        QVERIFY2(f.store->createArtifactSet({ QStringLiteral("set-p"),
                                              a,
                                              run,
                                              1,
                                              0,
                                              root.path(),
                                              root.filePath(QStringLiteral("p-1/archives")),
                                              {} },
                                            &error),
                 qPrintable(error));
        // A PAR2 alone: the set posts the original itself.
        f.scalar(QStringLiteral("INSERT INTO post_run_artifacts(artifact_set_id, sequence, path, "
                                "size, mtime, native_identity_json, role, publish) VALUES(?, 0, "
                                "?, 1, 'now', '{}', 'source', 1)"),
                 { QStringLiteral("set-p"),
                   makeOptions(QStringLiteral("par2only")).sources.first().path });
        auto inUse = [&](const QString &posted) {
            bool used = false;
            return f.store->sourcesInUse(a, posted, &used, &error) && used;
        };
        QVERIFY(!inUse(QStringLiteral("set-p"))); // posted whole
        QVERIFY(inUse(QStringLiteral("set-q")));  // another set posted: this one still needs them
        // Let go of and kept (keepRar): still needs them; kept by nobody: no more.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET state='invalidated', retained=1"));
        QVERIFY(inUse(QStringLiteral("set-q")));
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET retained=0"));
        QVERIFY(!inUse(QStringLiteral("set-q")));
    }

    void aResumeReadsItsKeptSetUnderItsOwnFolder()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("again"), true);
        const QString archive = root.filePath(QStringLiteral("again-1/archives/again.part1.rar"));
        PostHistoryStore::ArtifactSetPlan plan{ QStringLiteral("set-again"),
                                                a,
                                                f.queue->find(a)->runId,
                                                1,
                                                0,
                                                root.path(),
                                                root.filePath(QStringLiteral("again-1/archives")),
                                                {} };
        QString error;
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error));
        f.scalar(QStringLiteral("INSERT INTO post_run_artifacts(artifact_set_id, sequence, path, "
                                "size, mtime, native_identity_json, role, publish) VALUES(?, 0, "
                                "?, 1, 'now', '{}', 'archive', 1)"),
                 { QStringLiteral("set-again"), archive });
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        f.scalar(QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"), { a });
        // Its resume posts what is left: archives of its own kept set.
        PersistedQueueOptions o = makeOptions(QStringLiteral("again"), true);
        o.job.resumeHistoryPostId = a;
        o.sources.clear();
        PersistedSource left;
        left.path = archive;
        o.sources << left;
        const QueueCommandResult resumed = f.queue->enqueueExisting(a, o, Origin::Resume);
        QVERIFY2(resumed.ok(), qPrintable(resumed.message));
        QVERIFY(placesOf(*f.store, a, QStringLiteral("source")).isEmpty()); // its set holds them
        // Another post still may not touch them.
        PersistedQueueOptions other = makeOptions(QStringLiteral("other"));
        other.sources.first().path = archive;
        QVERIFY(!f.queue->submit(other, Origin::Quick, 0).ok());
    }

    void aResumeOfAnOlderSetReservesWhatItReads()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("older"), true);
        const QString archive = root.filePath(QStringLiteral("older-1/archives/older.part1.rar"));
        QString error;
        QVERIFY2(f.store->createArtifactSet({ QStringLiteral("set-old"),
                                              a,
                                              f.queue->find(a)->runId,
                                              1,
                                              0,
                                              root.path(),
                                              root.filePath(QStringLiteral("older-1/archives")),
                                              {} },
                                            &error),
                 qPrintable(error));
        f.scalar(QStringLiteral("INSERT INTO post_run_artifacts(artifact_set_id, sequence, path, "
                                "size, mtime, native_identity_json, role, publish) VALUES(?, 0, "
                                "?, 1, 'now', '{}', 'archive', 1)"),
                 { QStringLiteral("set-old"), archive });
        // As a base written before its folder was reserved.
        f.scalar(QStringLiteral("DELETE FROM post_path_refs WHERE role='workspace'"));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        f.scalar(QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"), { a });
        PersistedQueueOptions o = makeOptions(QStringLiteral("older"), true);
        o.job.resumeHistoryPostId = a;
        o.sources.clear();
        PersistedSource left;
        left.path = archive;
        o.sources << left;
        QVERIFY(f.queue->enqueueExisting(a, o, Origin::Resume).ok());
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("source")),
                 QStringList{ QStringLiteral("exact/read ") + *pathkey::of(archive) });
        // So a post deleting it is refused.
        PersistedQueueOptions other = makeOptions(QStringLiteral("other"));
        other.sources.first().path = archive;
        other.job.delFilesAfterPost = true;
        QVERIFY(!f.queue->submit(other, Origin::Quick, 0).ok());
    }

    void aRenameOutsideItsSetIsReservedFirst()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("hidden"), true);
        const QString run = f.queue->find(a)->runId;
        PostHistoryStore::ArtifactSetPlan plan{ QStringLiteral("set-h"),
                                                a,
                                                run,
                                                1,
                                                0,
                                                root.path(),
                                                root.filePath(QStringLiteral("h-1/archives")),
                                                root.filePath(QStringLiteral("h-1/staging")) };
        QString error;
        QVERIFY2(f.store->createArtifactSet(plan, &error), qPrintable(error));
        PostHistoryStore::SourceMove inSet;
        inSet.sequence = 0;
        inSet.sourcePath = root.filePath(QStringLiteral("src/a.bin"));
        inSet.stagedPath = root.filePath(QStringLiteral("h-1/staging/x1"));
        inSet.identityJson = QStringLiteral("{}");
        PostHistoryStore::SourceMove where = inSet;
        where.sequence = 1;
        where.stagedPath = root.filePath(QStringLiteral("src/x2")); // renamed where it is
        QVERIFY2(
            f.store->planSourceMoves(a, run, QStringLiteral("set-h"), { inSet, where }, &error),
            qPrintable(error));
        // In its set's folder: held by the set; where it is: held on its own.
        const QStringList places = placesOf(*f.store, a, QStringLiteral("source"));
        QVERIFY(places.contains(QStringLiteral("exact/destructive ")
                                + *pathkey::of(where.stagedPath, nullptr, pathkey::Last::Entry)));
        QVERIFY(!places.contains(QStringLiteral("exact/destructive ")
                                 + *pathkey::of(inSet.stagedPath, nullptr, pathkey::Last::Entry)));
        PersistedQueueOptions over = makeOptions(QStringLiteral("over"));
        over.job.nzbFilePath = where.stagedPath;
        over.job.overwriteNzb = true;
        QVERIFY(f.queue->find(f.queue->submit(over, Origin::Quick, 0).postIds.value(0))
                    ->options.job.nzbFilePath
                != where.stagedPath);
    }

    void sourcesAToolMayStillReadStayReserved()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("mac"), true);
        const QString run = f.queue->find(a)->runId;
        QString error;
        QVERIFY2(f.store->createArtifactSet({ QStringLiteral("set-m"),
                                              a,
                                              run,
                                              1,
                                              0,
                                              root.path(),
                                              root.filePath(QStringLiteral("m-1/archives")),
                                              {} },
                                            &error),
                 qPrintable(error));
        // A tool that ended alone: its descendants may still read the sources.
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               QStringLiteral("set-m"),
                                               QStringLiteral("unavailable"),
                                               QStringLiteral("starting"),
                                               {},
                                               &error));
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               QStringLiteral("set-m"),
                                               {},
                                               QStringLiteral("running"),
                                               {},
                                               &error));
        QVERIFY(f.store->recordToolSupervision(a,
                                               run,
                                               QStringLiteral("set-m"),
                                               {},
                                               QStringLiteral("exited"),
                                               {},
                                               &error));
        QVERIFY(f.store->releasePaths(a, &error)); // never those
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("source")).size(), 1);
        // An edit of its sources keeps them too.
        PersistedQueueOptions o = f.queue->find(a)->options;
        o.sources.first().path = QStringLiteral("/nonexistent/ngpost-queue-tests/next.bin");
        QVERIFY(f.queue->edit(a, o, f.queue->view()).ok());
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("source")).size(), 2);
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("source")).size(), 2);
        // Its set discarded once its tool and folder are settled: they go.
        QVERIFY2(f.store->discardArtifactSet(a, QStringLiteral("set-m"), &error),
                 qPrintable(error));
        QVERIFY(placesOf(*f.store, a, QStringLiteral("source")).isEmpty());
    }

    //! A finalization only is read again where it is admitted, and its
    //! manifest engaged in that very commit; it takes no source place, only its
    //! NZB's (lot C6.5d).
    void aFinalizationOnlyIsCheckedAgainWhereItIsAdmitted()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        f.scalar(QStringLiteral("UPDATE posts SET status='partial', nb_files=1 WHERE id=?"), { a });
        f.scalar(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                "size_bytes, total_articles, status) VALUES(?, 1, "
                                "'/m/a.bin', 20000, 2, 'posted')"),
                 { a });
        for (int part = 1; part <= 2; ++part)
            f.scalar(QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                    "SELECT id, ?, 'posted', ? FROM post_files WHERE post_id=?"),
                     { part, QStringLiteral("m%1@x").arg(part), a });
        auto runs = [&f, a] {
            return f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=?"), { a })
                .toInt();
        };
        auto engaged = [&f, a] {
            return f
                .scalar(QStringLiteral("SELECT COALESCE(transfer_manifest_complete, 0) FROM "
                                       "post_info WHERE post_id=?"),
                        { a })
                .toInt();
        };
        const int before = runs();
        PersistedQueueOptions o = makeOptions(QStringLiteral("a"));
        o.job.resumeHistoryPostId = a;
        // Something left to send since it was checked: refused, nothing written.
        f.scalar(QStringLiteral("UPDATE post_articles SET status='failed' WHERE part=2"));
        QCOMPARE(f.queue->enqueueExisting(a, o, Origin::Resume, 0, true).errorCode,
                 QStringLiteral("not_finalizable"));
        QCOMPARE(runs(), before);
        QCOMPARE(engaged(), 0);
        QVERIFY(!f.queue->find(a));
        f.scalar(QStringLiteral("UPDATE post_articles SET status='posted' WHERE part=2"));
        // Finalized meanwhile by another session: refused.
        const QString was = f.scalar(QStringLiteral("SELECT finalization_state FROM post_runs "
                                                    "WHERE post_id=?"),
                                     { a })
                                .toString();
        f.scalar(QStringLiteral("UPDATE post_runs SET finalization_state='complete' WHERE "
                                "post_id=?"),
                 { a });
        QCOMPARE(f.queue->enqueueExisting(a, o, Origin::Resume, 0, true).errorCode,
                 QStringLiteral("not_finalizable"));
        QCOMPARE(runs(), before);
        f.scalar(QStringLiteral("UPDATE post_runs SET finalization_state=? WHERE post_id=?"),
                 { was, a });
        // No count attests its whole (an earlier build's engaged manifest): refused.
        f.scalar(QStringLiteral("UPDATE posts SET nb_files=0 WHERE id=?"), { a });
        QCOMPARE(f.queue->enqueueExisting(a, o, Origin::Resume, 0, true).errorCode,
                 QStringLiteral("not_finalizable"));
        f.scalar(QStringLiteral("UPDATE posts SET nb_files=1 WHERE id=?"), { a });
        // The NFO it would copy beside its NZB taken by another post: a
        // finalization copies none, so it is not refused for it (66a.7).
        o.job.copyNfoWithNzb = true;
        PersistedQueueOptions other = makeOptions(QStringLiteral("b"));
        other.job.nzbFilePath = adjacentNfoPath(o.job.nzbFilePath);
        QVERIFY(f.queue->submit(other, Origin::Quick).ok());
        // Eligible: admitted, engaged in the same commit, its NZB's place only.
        QVERIFY(f.queue->enqueueExisting(a, o, Origin::Resume, 0, true).ok());
        QCOMPARE(runs(), before + 1);
        QCOMPARE(engaged(), 1);
        QCOMPARE(f.scalar(QStringLiteral("SELECT transfer_manifest_files FROM post_info WHERE "
                                         "post_id=?"),
                          { a })
                     .toInt(),
                 1);
        QVERIFY(placesOf(*f.store, a, QStringLiteral("source")).isEmpty());
        QVERIFY(!placesOf(*f.store, a, QStringLiteral("nzb")).isEmpty());
        QVERIFY(placesOf(*f.store, a, QStringLiteral("metadata")).isEmpty());
    }

    void aRunHeaderIsRecordedForItsOwnRunOnly()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const QString run = f.queue->find(a)->runId;
        PostHistoryStore::RunHeader header{ run,
                                            QStringLiteral("/w/a.head"),
                                            QStringLiteral("{}"),
                                            QStringLiteral("/w/a.nzb"),
                                            QStringLiteral("{}") };
        QString error;
        QVERIFY2(f.store->recordRunHeader(a, header, &error), qPrintable(error));
        const auto headers = f.store->runHeaders(a);
        QCOMPARE(headers.size(), 1);
        QCOMPARE(headers.first().headPath, header.headPath);
        QCOMPARE(headers.first().scratchPath, header.scratchPath);
        // Never for another run, nor without its witness.
        header.runId = QStringLiteral("not-the-run");
        QVERIFY(!f.store->recordRunHeader(a, header, &error));
        header.runId = run;
        header.headIdentityJson.clear();
        QVERIFY(!f.store->recordRunHeader(a, header, &error));
        QVERIFY(f.store->runHeaders(f.add(QStringLiteral("b"))).isEmpty());
    }

    void aScratchIsKnownWithoutAWitnessAndAReadCutShortSaysSo()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString first = f.queue->find(a)->runId;
        PostHistoryStore::RunHeader header{ first,
                                            QStringLiteral("/w/1.head"),
                                            QStringLiteral("{}"),
                                            QStringLiteral("/w/1.nzb"),
                                            QStringLiteral("{\"run\":1}") };
        QVERIFY2(f.store->recordRunHeader(a, header, &error), qPrintable(error));
        QVERIFY(f.queue->engineKeepForRestart(a, first, 0, true, false, true));
        QVERIFY(f.queue->engineActivate(a));
        const QString second = f.queue->find(a)->runId;
        // A run with no password writes no witness: its scratch is still
        // known by the file it is (lot C6.5).
        QVERIFY2(f.store->setRunScratchNzb(second,
                                           QStringLiteral("/w/2.nzb"),
                                           QStringLiteral("{\"run\":2}"),
                                           &error),
                 qPrintable(error));
        QCOMPARE(f.store->runHeaders(a, &error).size(), 1);
        const auto scratches = f.store->runScratches(a, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(scratches.size(), 2);
        QCOMPARE(scratches.at(0).scratchPath, QStringLiteral("/w/2.nzb"));
        QCOMPARE(scratches.at(1).scratchIdentityJson, QStringLiteral("{\"run\":1}"));
        // The first run's row cannot be computed: never taken for all of them.
        f.scalar(QStringLiteral("ALTER TABLE post_runs RENAME TO real_runs"));
        f.scalar(QStringLiteral(
            "CREATE VIEW post_runs AS SELECT run_id, post_id, run_no, CASE WHEN run_no=1 THEN "
            "abs(-9223372036854775808) ELSE head_path END AS head_path, head_identity_json, CASE "
            "WHEN run_no=1 THEN abs(-9223372036854775808) ELSE scratch_nzb_path END AS "
            "scratch_nzb_path, scratch_identity_json FROM real_runs"));
        error.clear();
        QVERIFY(f.store->runHeaders(a, &error).isEmpty());
        QVERIFY(!error.isEmpty());
        error.clear();
        QVERIFY(f.store->runScratches(a, &error).size() <= 1);
        QVERIFY(!error.isEmpty());
    }

    void aReadCutShortIsNeverTakenForAllOfIt()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("a"));
        f.scalar(QStringLiteral("INSERT INTO post_meta(post_id, key, value, scope) VALUES(?, "
                                "'first', '1', 'nzb'), (?, 'second', '2', 'nzb')"),
                 { a, a });
        f.scalar(QStringLiteral("INSERT INTO post_path_refs(post_id, role, path_key, scope, "
                                "access) VALUES(?, 'metadata', 'k1', 'exact', 'write'), (?, "
                                "'metadata', 'k2', 'exact', 'write')"),
                 { a, a });
        PostHistoryStore::PostInfoRecord record;
        QVERIFY2(f.store->loadPostInfoRecord(a, &record, &error), qPrintable(error));
        QCOMPARE(record.meta.size(), 2);
        const qsizetype places = f.store->livePathRefs(a, &error).size();
        QVERIFY(places >= 2);
        // A row that cannot be computed: the read breaks off, and says so
        // (lot C6.5): an NZB never loses metadata, a place is never missed.
        f.scalar(QStringLiteral("ALTER TABLE post_meta RENAME TO real_meta"));
        f.scalar(QStringLiteral("CREATE VIEW post_meta AS SELECT post_id, CASE WHEN key='second' "
                                "THEN abs(-9223372036854775808) ELSE key END AS key, value, scope "
                                "FROM real_meta"));
        f.scalar(QStringLiteral("ALTER TABLE post_path_refs RENAME TO real_refs"));
        f.scalar(QStringLiteral(
            "CREATE VIEW post_path_refs AS SELECT id, post_id, run_id, role, CASE WHEN "
            "path_key='k2' THEN abs(-9223372036854775808) ELSE path_key END AS path_key, scope, "
            "access, native_identity_json, released_at FROM real_refs"));
        error.clear();
        QVERIFY(!f.store->loadPostInfoRecord(a, &record, &error));
        QVERIFY(!error.isEmpty());
        error.clear();
        QVERIFY(f.store->livePathRefs(a, &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void aWatchedFileALivePostStandsForIsNotQueuedAgain()
    {
        Fixture f;
        QTemporaryDir root;
        const QString watched = root.filePath(QStringLiteral("movie.mkv"));
        auto write = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write("x") == 1;
        };
        QVERIFY(write(watched));
        auto options = [&root](const QString &source, const QString &name) {
            PersistedQueueOptions o = makeOptions(name);
            o.sources.first().path = source;
            o.job.nzbFilePath = root.filePath(name + QStringLiteral(".nzb"));
            return o;
        };
        const QueueCommandResult manual = f.queue->submit(options(watched,
                                                                  QStringLiteral("manual")),
                                                          Origin::Quick,
                                                          0);
        QVERIFY(manual.ok());
        // Reported by the watcher: the same file, already stood for.
        QueueCommandResult again = f.queue->submit(options(watched, QStringLiteral("auto")),
                                                   Origin::Auto,
                                                   0);
        QVERIFY(!again.ok());
        QCOMPARE(again.errorCode, QStringLiteral("already_represented"));
        // Even by another session's queue sharing the history.
        PostHistoryStore other(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        other.setOwnerId(QStringLiteral("owner-B"));
        HistoryQueueStore otherAdapter(&other);
        PostQueue otherQueue(&otherAdapter, QStringLiteral("queue-B"));
        QCOMPARE(
            otherQueue.submit(options(watched, QStringLiteral("b")), Origin::Auto, 0).errorCode,
            QStringLiteral("already_represented"));
        // An output of a live post is no new file either.
        QVERIFY(write(root.filePath(QStringLiteral("manual.nzb"))));
        QCOMPARE(f.queue
                     ->submit(options(root.filePath(QStringLiteral("manual.nzb")),
                                      QStringLiteral("nzb")),
                              Origin::Auto,
                              0)
                     .errorCode,
                 QStringLiteral("already_represented"));
        // Another file put at its name since: that one is new.
        QVERIFY(QFile::rename(watched, watched + QStringLiteral(".old")));
        QVERIFY(write(watched));
        QVERIFY(f.queue->submit(options(watched, QStringLiteral("auto")), Origin::Auto, 0).ok());
    }

    void aWatchedFileIsKnownByWhatItIsNotByItsName()
    {
        Fixture f;
        QTemporaryDir root;
        auto write = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write("x") == 1;
        };
        auto watched = [&root](const QStringList &sources, const QString &name) {
            PersistedQueueOptions o = makeOptions(name);
            o.sources.clear();
            for (const QString &path : sources) {
                PersistedSource source;
                source.path = path;
                source.isDir = QFileInfo(path).isDir();
                o.sources << source;
            }
            o.job.inputPaths = { sources.first() };
            o.job.nzbFilePath = root.filePath(name + QStringLiteral(".nzb"));
            return o;
        };
        const QString film = root.filePath(QStringLiteral("film.mkv"));
        const QString nfo = root.filePath(QStringLiteral("film.nfo"));
        const QString subs = root.filePath(QStringLiteral("film.srt"));
        QVERIFY(write(film) && write(nfo) && write(subs));
        QVERIFY(
            f.queue->submit(watched({ film, nfo }, QStringLiteral("film")), Origin::Auto, 0).ok());
        // A new file bundled with the same .nfo is new all the same.
        QVERIFY(
            f.queue->submit(watched({ subs, nfo }, QStringLiteral("subs")), Origin::Auto, 0).ok());
#ifndef Q_OS_WIN
        // Another name of the same file: a hard link, a symbolic link.
        const QString hard = root.filePath(QStringLiteral("hard.mkv"));
        QVERIFY(::link(QFile::encodeName(film).constData(), QFile::encodeName(hard).constData())
                == 0);
        QCOMPARE(
            f.queue->submit(watched({ hard }, QStringLiteral("hard")), Origin::Auto, 0).errorCode,
            QStringLiteral("already_represented"));
        const QString soft = root.filePath(QStringLiteral("soft.mkv"));
        QVERIFY(QFile::link(film, soft));
        QCOMPARE(
            f.queue->submit(watched({ soft }, QStringLiteral("soft")), Origin::Auto, 0).errorCode,
            QStringLiteral("already_represented"));
#endif
        // A folder put at a folder's name since is another folder.
        const QString show = root.filePath(QStringLiteral("show"));
        QVERIFY(QDir(root.path()).mkpath(QStringLiteral("show")));
        QVERIFY(f.queue->submit(watched({ show }, QStringLiteral("show")), Origin::Auto, 0).ok());
        QCOMPARE(
            f.queue->submit(watched({ show }, QStringLiteral("again")), Origin::Auto, 0).errorCode,
            QStringLiteral("already_represented"));
        // Moved aside, not removed: its inode cannot come back for the new one.
        QVERIFY(QDir(root.path()).rename(QStringLiteral("show"), QStringLiteral("show.old")));
        QVERIFY(QDir(root.path()).mkpath(QStringLiteral("show")));
        QVERIFY(f.queue->submit(watched({ show }, QStringLiteral("new")), Origin::Auto, 0).ok());
    }

    void anOutputLetGoIsStillKnownAsOurs()
    {
        Fixture f;
        QTemporaryDir root;
        PersistedQueueOptions o = makeOptions(QStringLiteral("out"));
        o.job.nzbFilePath = root.filePath(QStringLiteral("out.nzb"));
        const qint64 a = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(a));
        QFile nzb(o.job.nzbFilePath);
        QVERIFY(nzb.open(QIODevice::WriteOnly) && nzb.write("<nzb/>") == 6);
        nzb.close();
        QString error;
        QVERIFY2(f.store->recordOutputIdentity(a,
                                               QStringLiteral("nzb"),
                                               o.job.nzbFilePath,
                                               NativeFileIdentity::of(o.job.nzbFilePath)->toJson(),
                                               &error),
                 qPrintable(error));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok()); // let go
        // Another instance's watcher reports it late: still the post's own.
        PostHistoryStore other(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        other.setOwnerId(QStringLiteral("owner-B"));
        HistoryQueueStore otherAdapter(&other);
        PostQueue otherQueue(&otherAdapter, QStringLiteral("queue-B"));
        PersistedQueueOptions late = makeOptions(QStringLiteral("late"));
        late.sources.first().path = o.job.nzbFilePath;
        late.job.inputPaths = { o.job.nzbFilePath };
        late.job.nzbFilePath = root.filePath(QStringLiteral("late.nzb"));
        QCOMPARE(otherQueue.submit(late, Origin::Auto, 0).errorCode,
                 QStringLiteral("already_represented"));
        // Another file put at its name since is new (the old one kept aside,
        // so that its inode cannot come back).
        QVERIFY(QFile::rename(o.job.nzbFilePath, o.job.nzbFilePath + QStringLiteral(".old")));
        QVERIFY(nzb.open(QIODevice::WriteOnly) && nzb.write("other") == 5);
        nzb.close();
        QVERIFY(otherQueue.submit(late, Origin::Auto, 0).ok());
    }

    void anOutputKeepsEveryIdentityItWasPublishedWith()
    {
        Fixture f;
        QTemporaryDir root;
        PersistedQueueOptions o = makeOptions(QStringLiteral("kept"));
        o.job.nzbFilePath = root.filePath(QStringLiteral("kept.nzb"));
        const qint64 a = f.queue->submit(o, Origin::Quick, 0).postIds.value(0);
        QVERIFY(f.queue->find(a));
        auto write = [](const QString &path, const QByteArray &body) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(body) == body.size();
        };
        // Published (A), then a retry stages another file (B) that never takes the name.
        QVERIFY(write(o.job.nzbFilePath, "A"));
        QVERIFY(write(root.filePath(QStringLiteral("staged-b")), "B"));
        QString error;
        QVERIFY2(f.store->recordOutputIdentity(a,
                                               QStringLiteral("nzb"),
                                               o.job.nzbFilePath,
                                               NativeFileIdentity::of(o.job.nzbFilePath)->toJson(),
                                               &error),
                 qPrintable(error));
        QVERIFY2(f.store->recordOutputIdentity(
                     a,
                     QStringLiteral("nzb"),
                     o.job.nzbFilePath,
                     NativeFileIdentity::of(root.filePath(QStringLiteral("staged-b")))->toJson(),
                     &error),
                 qPrintable(error));
        QCOMPARE(placesOf(*f.store, a, QStringLiteral("nzb")).size(), 1); // one place
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        // A is still known as the post's own when reported late.
        PersistedQueueOptions late = makeOptions(QStringLiteral("late"));
        late.sources.first().path = o.job.nzbFilePath;
        late.job.inputPaths = { o.job.nzbFilePath };
        late.job.nzbFilePath = root.filePath(QStringLiteral("late.nzb"));
        QCOMPARE(f.queue->submit(late, Origin::Auto, 0).errorCode,
                 QStringLiteral("already_represented"));
        // Nothing recorded for a place the post does not hold.
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(!f.store->recordOutputIdentity(b,
                                               QStringLiteral("metadata"),
                                               root.filePath(QStringLiteral("elsewhere.nfo")),
                                               QStringLiteral("{}"),
                                               &error));
        QVERIFY2(error.startsWith(QStringLiteral("output_not_reserved")), qPrintable(error));
    }

    void aRefusalSaysWhetherAskingAgainMayHelp()
    {
        Fixture f;
        QTemporaryDir root;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QString error;
        QVERIFY2(f.store->createArtifactSet({ QStringLiteral("set-a"),
                                              a,
                                              f.queue->find(a)->runId,
                                              1,
                                              0,
                                              root.path(),
                                              root.filePath(QStringLiteral("a-1/archives")),
                                              {} },
                                            &error),
                 qPrintable(error));
        // A place another live post holds, for now.
        PersistedQueueOptions inside = makeOptions(QStringLiteral("b"));
        inside.job.nzbFilePath = root.filePath(QStringLiteral("a-1/b.nzb"));
        QCOMPARE(f.queue->submit(inside, Origin::Auto, 0).errorCode,
                 QStringLiteral("path_reserved"));
        // A history another process holds past every attempt.
        struct BusyTimeoutReset
        {
            ~BusyTimeoutReset() { PostHistoryStore::resetBusyTimeoutForTest(); }
        } reset;
        PostHistoryStore::setBusyTimeoutForTest(50);
        Fixture h;
        const QString db = h.dir.filePath(QStringLiteral("history.sqlite"));
        h.add(QStringLiteral("first"));
        std::promise<bool> held;
        std::thread holder([db, &held] {
            {
                QSqlDatabase c = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                           QStringLiteral("busy-holder"));
                c.setDatabaseName(db);
                held.set_value(c.open() && QSqlQuery(c).exec(QStringLiteral("BEGIN IMMEDIATE")));
                std::this_thread::sleep_for(std::chrono::milliseconds(2000));
                QSqlQuery(c).exec(QStringLiteral("COMMIT"));
            }
            QSqlDatabase::removeDatabase(QStringLiteral("busy-holder"));
        });
        const bool holding = held.get_future().get();
        const QueueCommandResult busy = h.queue->submit(makeOptions(QStringLiteral("second")),
                                                        Origin::Auto,
                                                        0);
        holder.join();
        QVERIFY(holding);
        QCOMPARE(busy.errorCode, QStringLiteral("store_busy"));
    }

    void anEditedDestinationIsChosenAndReservedAgain()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        PersistedQueueOptions o = f.queue->find(b)->options;
        o.job.nzbFilePath = f.queue->find(a)->options.job.nzbFilePath;
        QVERIFY(f.queue->edit(b, o, f.queue->view()).ok());
        const QString moved = QStringLiteral("/nonexistent/ngpost-queue-tests/a_1.nzb");
        QCOMPARE(f.queue->find(b)->options.job.nzbFilePath, moved);
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT nzb_path FROM posts WHERE id=?"), { b }).toString(),
            moved);
        // b.nzb let go, the new place held.
        QCOMPARE(placesOf(*f.store, b, QStringLiteral("nzb")),
                 QStringList{ QStringLiteral("exact/write ") + *pathkey::of(moved) });
        // b.nzb is free again.
        const qint64 c = f.add(QStringLiteral("b"));
        QCOMPARE(f.queue->find(c)->options.job.nzbFilePath,
                 makeOptions(QStringLiteral("b")).job.nzbFilePath);
    }

    void leavingTheQueueLetsThePlacesGo()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->remove({ a }, RemovePolicy::Default, f.queue->view()).ok());
        QVERIFY(f.store->livePathRefs(a).isEmpty());
        const qint64 again = f.add(QStringLiteral("a"));
        QCOMPARE(f.queue->find(again)->options.job.nzbFilePath,
                 makeOptions(QStringLiteral("a")).job.nzbFilePath);
    }

    void aResumeTakesBackItsOwnPlaceOrNone()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue->remove({ a, c }, RemovePolicy::Default, f.queue->view()).ok());
        f.scalar(QStringLiteral("UPDATE posts SET status='partial' WHERE id IN (?, ?)"), { a, c });
        PersistedQueueOptions o = makeOptions(QStringLiteral("a"));
        o.job.resumeHistoryPostId = a;
        QVERIFY(f.queue->enqueueExisting(a, o, Origin::Resume).ok());
        QCOMPARE(f.store->livePathRefs(a).size(), 2);
        QCOMPARE(f.queue->find(a)->options.job.nzbFilePath, o.job.nzbFilePath); // never renamed
        QCOMPARE(f.queue->find(f.add(QStringLiteral("a")))->options.job.nzbFilePath,
                 QStringLiteral("/nonexistent/ngpost-queue-tests/a_1.nzb"));
        // Its place taken meanwhile by another live post: no resume under another name.
        f.add(QStringLiteral("c"));
        PersistedQueueOptions oc = makeOptions(QStringLiteral("c"));
        oc.job.resumeHistoryPostId = c;
        const QueueCommandResult refused = f.queue->enqueueExisting(c, oc, Origin::Resume);
        QVERIFY(!refused.ok());
        QVERIFY2(refused.message.contains(QStringLiteral("path_reserved")),
                 qPrintable(refused.message));
        QVERIFY(!f.queue->find(c));
    }

    void processesAdmittingOnePlaceGetDistinctOnes()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const QString asked = makeOptions(QStringLiteral("race")).job.nzbFilePath;
        std::vector<std::unique_ptr<QProcess>> racers;
        for (int i = 0; i < 4; ++i) {
            racers.push_back(std::make_unique<QProcess>());
            racers.back()->setProcessChannelMode(QProcess::SeparateChannels);
            racers.back()->start(QCoreApplication::applicationFilePath(),
                                 { QStringLiteral("--admit"),
                                   db,
                                   QStringLiteral("owner-%1").arg(i),
                                   QStringLiteral("queue-%1").arg(i),
                                   asked });
        }
        QSet<QString> chosen;
        for (auto &racer : racers) {
            QVERIFY(racer->waitForFinished(30000));
            QVERIFY2(racer->exitCode() == 0, racer->readAllStandardError().constData());
            chosen.insert(QString::fromUtf8(racer->readAllStandardOutput()).trimmed());
        }
        const QSet<QString> expected{ asked,
                                      QStringLiteral("/nonexistent/ngpost-queue-tests/race_1.nzb"),
                                      QStringLiteral("/nonexistent/ngpost-queue-tests/race_2.nzb"),
                                      QStringLiteral(
                                          "/nonexistent/ngpost-queue-tests/race_3.nzb") };
        QCOMPARE(chosen, expected);
    }

    void processesRacingForOnePlaceLeaveItToOne()
    {
        Fixture f;
        QList<qint64> posts;
        for (int i = 0; i < 5; ++i)
            posts << f.add(QStringLiteral("p%1").arg(i));
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        std::vector<std::unique_ptr<QProcess>> racers;
        for (const qint64 post : std::as_const(posts)) {
            racers.push_back(std::make_unique<QProcess>());
            racers.back()->setProcessChannelMode(QProcess::ForwardedErrorChannel);
            racers.back()->start(QCoreApplication::applicationFilePath(),
                                 { QStringLiteral("--reserve"),
                                   db,
                                   QString::number(post),
                                   f.queue->find(post)->runId,
                                   QStringLiteral("/x/race.nzb") });
        }
        int won = 0;
        int lost = 0;
        for (auto &racer : racers) {
            QVERIFY(racer->waitForFinished(30000));
            QCOMPARE(racer->exitStatus(), QProcess::NormalExit);
            won += racer->exitCode() == 0 ? 1 : 0;
            lost += racer->exitCode() == 3 ? 1 : 0;
        }
        QCOMPARE(won, 1);
        QCOMPARE(lost, 4);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE "
                                         "path_key='/x/race.nzb' AND released_at IS NULL"))
                     .toInt(),
                 1);
    }

    void anotherProcessNeverTakesAReservedPlace()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        PostHistoryStore::PathRef nzb;
        nzb.role = QStringLiteral("nzb");
        nzb.key = QStringLiteral("/x/same.nzb");
        nzb.scope = QStringLiteral("exact");
        nzb.access = QStringLiteral("write");
        QString error;
        QVERIFY(f.store->reservePaths(a, f.queue->find(a)->runId, { nzb }, &error));
        // Another connection to the same file, as another ngPost would hold.
        PostHistoryStore other(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        other.setOwnerId(QStringLiteral("owner-A"));
        QVERIFY(!other.reservePaths(b, f.queue->find(b)->runId, { nzb }, &error));
        QVERIFY2(error.startsWith(QStringLiteral("path_reserved")), qPrintable(error));
        // Nor does a session that does not own the post let it go.
        other.setOwnerId(QStringLiteral("owner-B"));
        QVERIFY(!other.releasePaths(a, &error));
        QCOMPARE(f.store->livePathRefs(a).size(), 3);
    }

    void anEarlierV6DatabaseAcceptsPostedOriginals()
    {
        // Lot C5.8: role 'source' (an original a PAR2 alone posts) widened in place.
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("history.sqlite"));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("c57"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value "
                                          "TEXT)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('version', '6')")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE post_run_artifacts (artifact_set_id TEXT NOT NULL, sequence INTEGER "
                "NOT NULL CHECK(sequence >= 0), path TEXT NOT NULL, size INTEGER NOT NULL "
                "CHECK(size >= 0), mtime TEXT NOT NULL, native_identity_json TEXT NOT NULL, role "
                "TEXT NOT NULL CHECK(role IN ('archive','par2','nfo','staged_source')), publish "
                "INTEGER NOT NULL CHECK(publish IN (0,1)), groups TEXT, PRIMARY "
                "KEY(artifact_set_id, sequence))")));
            QVERIFY(q.exec(QStringLiteral(
                "INSERT INTO post_run_artifacts VALUES('kept', 0, '/a.rar', 1, '1', '{}', "
                "'archive', 1, NULL)")));
            QVERIFY(!q.exec(QStringLiteral(
                "INSERT INTO post_run_artifacts VALUES('kept', 1, '/a.bin', 1, '1', '{}', "
                "'source', 1, NULL)")));
            q.finish();
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("c57"));
        PostHistoryStore store(path, true);
        QString error;
        QVERIFY2(store.initialize(&error), qPrintable(error));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("c57-check"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM post_run_artifacts")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 1); // its row kept
            QVERIFY2(q.exec(QStringLiteral(
                         "INSERT INTO post_run_artifacts VALUES('kept', 1, '/a.bin', 1, '1', "
                         "'{}', 'source', 1, NULL)")),
                     qPrintable(q.lastError().text()));
            QVERIFY(!q.exec(QStringLiteral(
                "INSERT INTO post_run_artifacts VALUES('kept', 2, '/b', 1, '1', '{}', 'other', "
                "1, NULL)")));
            q.finish();
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("c57-check"));
    }

    void anEarlierV6DatabaseGainsTheSupervisionColumns()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("history.sqlite"));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("early-v6"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value "
                                          "TEXT)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('version', '6')")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE post_artifact_sets (artifact_set_id TEXT PRIMARY KEY NOT NULL, "
                "post_id INTEGER NOT NULL, created_by_run TEXT NOT NULL, generation INTEGER NOT "
                "NULL, recipe_revision INTEGER NOT NULL, state TEXT NOT NULL, retained INTEGER NOT "
                "NULL DEFAULT 0, root TEXT NOT NULL, archive_dir TEXT, staging_dir TEXT, "
                "marker_identity_json TEXT, bytes INTEGER NOT NULL DEFAULT 0, created_at TEXT NOT "
                "NULL, UNIQUE(post_id, generation), UNIQUE(post_id, artifact_set_id))")));
            // A set let go of and one posted, as an earlier build left them.
            QVERIFY(q.exec(QStringLiteral(
                "INSERT INTO post_artifact_sets(artifact_set_id, post_id, created_by_run, "
                "generation, recipe_revision, state, root, created_at) VALUES "
                "('old-let-go', 1, 'r', 1, 0, 'invalidated', '/r', 'now'), "
                "('old-posted', 1, 'r', 2, 0, 'verified', '/r', 'now')")));
            QVERIFY(q.exec(QStringLiteral(
                "INSERT INTO post_artifact_sets(artifact_set_id, post_id, created_by_run, "
                "generation, recipe_revision, state, retained, root, created_at) VALUES "
                "('old-kept', 1, 'r', 3, 0, 'invalidated', 1, '/r', 'now')")));
            q.finish();
            db.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("early-v6"));
        PostHistoryStore store(path, true);
        QString error;
        QVERIFY2(store.initialize(&error), qPrintable(error));
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                    QStringLiteral("early-v6-check"));
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QStringList columns;
        {
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("PRAGMA table_info(post_artifact_sets)")));
            while (q.next())
                columns << q.value(1).toString();
            // Lot C5.11: what a post deleting its sources may delete.
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE "
                                          "name='post_source_inventory'")));
            QVERIFY(q.next() && q.value(0).toInt() == 1);
        }
        db.close();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(QStringLiteral("early-v6-check"));
        for (const char *column :
             { "supervision", "tool_state", "tool_identity_json", "retention_known" })
            QVERIFY2(columns.contains(QLatin1String(column)), column);
        // A set an earlier build let go of and kept is known to be kept; one it
        // let go of without keeping may have lost keepRar at a resume, and what
        // keepRar wanted for a posted one never was: unknown, they stay.
        auto known = [&path](const char *set) {
            const QString name = QStringLiteral("early-v6-known");
            int value = -1;
            {
                QSqlDatabase check = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                check.setDatabaseName(path);
                QSqlQuery q(check);
                if (check.open()
                    && q.exec(QStringLiteral("SELECT retention_known FROM post_artifact_sets WHERE "
                                             "artifact_set_id='%1'")
                                  .arg(QLatin1String(set)))
                    && q.next())
                    value = q.value(0).toInt();
            }
            QSqlDatabase::removeDatabase(name);
            return value;
        };
        QCOMPARE(known("old-kept"), 1);
        QCOMPARE(known("old-let-go"), 0);
        QCOMPARE(known("old-posted"), 0);
    }

    void normalizationSparesLiveOwners()
    {
        Fixture f;
        const qint64 mine = f.add(QStringLiteral("mine"));
        QVERIFY(f.store->markPostStarted(mine));
        f.store->setOwnerId(QStringLiteral("owner-B"));
        const qint64 other = f.add(QStringLiteral("other"));
        QVERIFY(f.store->markPostStarted(other));
        QString error;
        QVERIFY2(f.store->normalizeInterruptedPosts({ QStringLiteral("owner-B") }, &error),
                 qPrintable(error));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { other }).toString(),
            QStringLiteral("posting")); // a live owner's post is untouched
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { mine }).toString(),
            QStringLiteral("posting")); // still in a queue: never declared cancelled
    }

    void legacyCleanupSparesLockedOwners()
    {
        Fixture f;
        auto other = std::make_unique<OwnerLock>(f.dir.filePath(QStringLiteral("history.sqlite")));
        QVERIFY(other->acquire());
        f.store->setOwnerId(other->ownerId());
        const qint64 theirs = f.add(QStringLiteral("theirs"));
        QVERIFY(f.store->markPostStarted(theirs));
        // Out of any queue: only its owner's lock protects it now.
        f.scalar(QStringLiteral("DELETE FROM post_queue WHERE post_id=?"), { theirs });
        f.store->setOwnerId({}); // a second session, through the historical entry point
        QString error;
        QVERIFY2(f.store->markPostCrashedArticlesUnknown(&error), qPrintable(error));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { theirs }).toString(),
            QStringLiteral("posting"));
        other.reset(); // that session ended without cleaning up
        QVERIFY2(f.store->markPostCrashedArticlesUnknown(&error), qPrintable(error));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { theirs }).toString(),
            QStringLiteral("cancelled"));
    }

    //! The other instances' lists, as the queue tab shows them (lot C7b.4):
    //! never this session's, display columns only, each with what its owner's
    //! lock tells, and nothing written by the read.
    void foreignQueuesAreTheOtherInstancesListsOnly()
    {
        Fixture f;
        const qint64 mine = f.add(QStringLiteral("mine"));
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        // This session's owner in another list too: still not another instance.
        PostQueue mineElsewhere(f.adapter.get(), QStringLiteral("queue-A2"));
        const qint64 mine2 = mineElsewhere
                                 .submit(makeOptions(QStringLiteral("mine2")), Origin::Quick, 0)
                                 .postIds.value(0);
        auto secret = [](const QString &name) {
            PersistedQueueOptions o = makeOptions(name);
            o.job.rarPass = QStringLiteral("secret-%1").arg(name);
            o.passwordOrigin = PasswordOrigin::Generated;
            return o;
        };
        // A running instance, its lock held: its queue and a lot it set aside.
        OwnerLock live(db);
        QVERIFY(live.acquire());
        PostHistoryStore liveStore(db, true);
        liveStore.setOwnerId(live.ownerId());
        HistoryQueueStore liveAdapter(&liveStore);
        PostQueue liveQueue(&liveAdapter, QStringLiteral("queue-B"));
        const qint64 b1 = liveQueue.submit(secret(QStringLiteral("b1")), Origin::Auto, 0)
                              .postIds.value(0);
        const qint64 b2 = liveQueue.submit(secret(QStringLiteral("b2")), Origin::Cli, 0)
                              .postIds.value(0);
        const qint64 b3 = liveQueue.submit(secret(QStringLiteral("b3")), Origin::Quick, 2)
                              .postIds.value(0);
        QVERIFY(liveQueue.setHeld({ b2 }, true, liveQueue.view()).ok());
        QVERIFY(liveQueue.deferEntries({ b3 }).ok());
        // An instance that ended without closing: its lock free again.
        qint64 c1 = 0;
        {
            OwnerLock gone(db);
            QVERIFY(gone.acquire());
            PostHistoryStore goneStore(db, true);
            goneStore.setOwnerId(gone.ownerId());
            HistoryQueueStore goneAdapter(&goneStore);
            PostQueue goneQueue(&goneAdapter, QStringLiteral("queue-C"));
            c1 = goneQueue.submit(secret(QStringLiteral("c1")), Origin::Drop, 0).postIds.value(0);
        }
        // A list nobody holds.
        qint64 d1 = 0;
        {
            PostHistoryStore nobodyStore(db, true);
            nobodyStore.setOwnerId(QStringLiteral("owner-D"));
            HistoryQueueStore nobodyAdapter(&nobodyStore);
            PostQueue nobodyQueue(&nobodyAdapter, QStringLiteral("queue-D"));
            d1 = nobodyQueue.submit(secret(QStringLiteral("d1")), Origin::Resume, 0)
                     .postIds.value(0);
        }
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=?"), { d1 });
        // An owner whose lock file says nothing (empty): whether it runs is unknown.
        qint64 e1 = 0;
        {
            QString unreadable;
            {
                OwnerLock silent(db);
                QVERIFY(silent.acquire());
                unreadable = silent.ownerId();
            }
            QFile empty(OwnerLock::lockPath(db, unreadable));
            QVERIFY(empty.open(QIODevice::WriteOnly));
            empty.close();
            PostHistoryStore silentStore(db, true);
            silentStore.setOwnerId(unreadable);
            HistoryQueueStore silentAdapter(&silentStore);
            PostQueue silentQueue(&silentAdapter, QStringLiteral("queue-E"));
            e1 = silentQueue.submit(secret(QStringLiteral("e1")), Origin::Auto, 0).postIds.value(0);
        }
        // This session's queue, whoever its posts' owner: never another instance's.
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=?"), { mine });
        QVERIFY(mine > 0 && mine2 > 0 && b1 > 0 && b2 > 0 && b3 > 0 && c1 > 0 && d1 > 0 && e1 > 0);
        const auto written = [&f] {
            return f.scalar(QStringLiteral("SELECT group_concat(post_id || ':' || queue_id || ':' "
                                           "|| restore_state || ':' || position || ':' || "
                                           "updated_at, '|') FROM post_queue"))
                       .toString()
                + f.scalar(QStringLiteral("SELECT group_concat(id || ':' || COALESCE(owner_id, "
                                          "'') || ':' || status, '|') FROM posts"))
                      .toString()
                + f.scalar(QStringLiteral("SELECT group_concat(queue_id || restore_state || "
                                          "order_revision, '|') FROM post_queue_orders"))
                      .toString();
        };
        const QString before = written();
        QString error;
        const auto lists = f.store->foreignQueues(QStringLiteral("queue-A"), &error);
        QVERIFY2(lists, qPrintable(error));
        QCOMPARE(written(), before); // read only
        QCOMPARE(lists->size(), 5);
        const ForeignQueue &running = lists->at(0);
        QCOMPARE(running.queueId, QStringLiteral("queue-B"));
        QVERIFY(!running.deferred);
        QCOMPARE(running.owner, ForeignQueue::Owner::Alive);
        QCOMPARE(running.rows.size(), 2);
        QCOMPARE(running.rows.at(0).postId, b1);
        QCOMPARE(running.rows.at(0).rank, 1);
        QCOMPARE(running.rows.at(0).origin, QStringLiteral("auto"));
        QCOMPARE(running.rows.at(0).stage, QStringLiteral("queued"));
        QCOMPARE(
            running.rows.at(0).name,
            f.scalar(QStringLiteral("SELECT nzb_name FROM posts WHERE id=?"), { b1 }).toString());
        QVERIFY(running.rows.at(0).enqueuedAt.isValid());
        QCOMPARE(running.rows.at(0).sourceBytes, qint64(1000));
        QCOMPARE(running.rows.at(1).postId, b2);
        QCOMPARE(running.rows.at(1).rank, 2);
        QVERIFY(running.rows.at(1).held);
        QCOMPARE(running.rows.at(1).origin, QStringLiteral("cli"));
        const ForeignQueue &setAside = lists->at(1);
        QCOMPARE(setAside.queueId, QStringLiteral("queue-B"));
        QVERIFY(setAside.deferred);
        QCOMPARE(setAside.owner, ForeignQueue::Owner::Alive);
        QCOMPARE(setAside.rows.size(), 1);
        QCOMPARE(setAside.rows.at(0).postId, b3);
        QCOMPARE(lists->at(2).queueId, QStringLiteral("queue-C"));
        QCOMPARE(lists->at(2).owner, ForeignQueue::Owner::Ended);
        QCOMPARE(lists->at(2).rows.at(0).postId, c1);
        QCOMPARE(lists->at(3).queueId, QStringLiteral("queue-D"));
        QCOMPARE(lists->at(3).owner, ForeignQueue::Owner::Nobody);
        QCOMPARE(lists->at(3).rows.at(0).postId, d1);
        QCOMPARE(lists->at(4).queueId, QStringLiteral("queue-E"));
        QCOMPARE(lists->at(4).owner, ForeignQueue::Owner::Unknown);
        QCOMPARE(lists->at(4).rows.at(0).postId, e1);
        // Read for no session (no owner, no queue named): nothing taken for
        // ours, the lists of owners shown too (review 134.6).
        f.store->setOwnerId(QString());
        const auto anyone = f.store->foreignQueues(QString(), &error);
        QVERIFY2(anyone, qPrintable(error));
        QCOMPARE(anyone->size(), 7); // queue-A and queue-A2 among them
        QCOMPARE(anyone->at(2).queueId, QStringLiteral("queue-B"));
        QCOMPARE(anyone->at(2).rows.size(), 2);
        f.store->setOwnerId(QStringLiteral("owner-A"));
        // Emptied there: gone from the next read.
        QVERIFY(liveQueue.remove({ b1, b2 }, RemovePolicy::Default, liveQueue.view()).ok());
        const auto again = f.store->foreignQueues(QStringLiteral("queue-A"), &error);
        QVERIFY2(again, qPrintable(error));
        QCOMPARE(again->size(), 4);
        QCOMPARE(again->at(0).queueId, QStringLiteral("queue-B"));
        QVERIFY(again->at(0).deferred);
    }

    //! --queue_list reads a history no session holds open: every list of it,
    //! through a read-only connection, nothing changed in its file (lot C8b).
    void everyQueueIsReadWithoutWritingTheHistory()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        const qint64 c = f.add(QStringLiteral("c"));
        QVERIFY(f.queue->setHeld({ b }, true, f.queue->view()).ok());
        QVERIFY(f.queue->deferEntries({ c }).ok());
        f.scalar(QStringLiteral("UPDATE post_queue SET blocked_reason='resources', "
                                "blocked_params_json='{\"required\":12}' WHERE post_id=?"),
                 { a });
        const auto contents = [&db] {
            QFile file(db);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const QByteArray before = contents();
        const QStringList connections = QSqlDatabase::connectionNames();
        QString error;
        const auto lists = PostHistoryStore::readAllQueues(db, &error);
        QVERIFY2(lists, qPrintable(error));
        QCOMPARE(contents(), before);
        QCOMPARE(QSqlDatabase::connectionNames(), connections); // its own is gone
        QCOMPARE(QFileInfo(lists->database).canonicalFilePath(), QFileInfo(db).canonicalFilePath());
        QCOMPARE(lists->lists.size(), 2);
        QCOMPARE(lists->lists.at(0).queueId, QStringLiteral("queue-A"));
        QVERIFY(!lists->lists.at(0).deferred && lists->lists.at(1).deferred);
        QCOMPARE(lists->lists.at(0).owner,
                 ForeignQueue::Owner::Unknown); // "owner-A" is no owner id
        QCOMPARE(lists->lists.at(0).rows.size(), 2);
        QCOMPARE(lists->lists.at(0).rows.at(0).postId, a);
        QCOMPARE(lists->lists.at(0).rows.at(0).block.code, QStringLiteral("resources"));
        QCOMPARE(
            lists->lists.at(0).rows.at(0).block.params.value(QStringLiteral("required")).toInt(),
            12);
        QVERIFY(!lists->lists.at(0).rows.at(1).blocked && lists->lists.at(0).rows.at(1).held);
        QCOMPARE(lists->lists.at(0).rows.at(1).rank, 2);
        QCOMPARE(lists->lists.at(1).rows.at(0).postId, c);
        QCOMPARE(lists->lists.at(1).rows.at(0).rank, 1);

        // Closed by its last session, WAL mode kept and no "-wal" left: read
        // without leaving one, from a folder that takes no new file either.
        f.queue.reset();
        f.adapter.reset();
        f.store.reset();
        const auto files = [&f] {
            return QDir(f.dir.path()).entryList(QDir::Files | QDir::Hidden, QDir::Name);
        };
        const QStringList closed = files();
        QVERIFY(!closed.contains(QStringLiteral("history.sqlite-wal")));
        const auto alone = PostHistoryStore::readAllQueues(db, &error);
        QVERIFY2(alone, qPrintable(error));
        QCOMPARE(alone->lists.size(), 2);
        QCOMPARE(alone->lists.at(0).rows.size(), 2);
        QCOMPARE(files(), closed);
    }

    //! A history without WAL mode, a crash's journal beside it: what that
    //! journal takes back is never shown.
    void aListedHistoryNeverShowsWhatItsJournalTakesBack()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("rollback.sqlite"));
        {
            PostHistoryStore store(db, true);
            HistoryQueueStore adapter(&store);
            PostQueue queue(&adapter, QStringLiteral("queue-A"));
            QVERIFY(queue.submit(makeOptions(QStringLiteral("a")), Origin::Cli, 0).ok());
        }
        const QString crashed = dir.filePath(QStringLiteral("crashed.sqlite"));
        const QString journal = QStringLiteral("-journal");
        {
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                         QStringLiteral("raw-crash"));
            raw.setDatabaseName(db);
            QVERIFY(raw.open());
            QSqlQuery q(raw);
            QVERIFY(q.exec(QStringLiteral("PRAGMA journal_mode=DELETE")) && q.next());
            QCOMPARE(q.value(0).toString(), QStringLiteral("delete"));
            q.finish();
            // Pages spilled to the file before the commit, as a crash leaves
            // them: the queue's one, the rest of the file as it was.
            for (const char *sql : { "CREATE TABLE spill(x)",
                                     "PRAGMA cache_size=1",
                                     "PRAGMA cache_spill=1",
                                     "BEGIN",
                                     "UPDATE post_queue SET held=1",
                                     "INSERT INTO spill WITH RECURSIVE n(i) AS (SELECT 1 UNION "
                                     "ALL SELECT i+1 FROM n WHERE i<200) SELECT "
                                     "randomblob(3000) FROM n" })
                QVERIFY2(q.exec(QLatin1String(sql)), sql);
            QVERIFY(QFile::copy(db, crashed));
            QVERIFY(QFile::copy(db + journal, crashed + journal));
            QVERIFY(q.exec(QStringLiteral("ROLLBACK")));
        }
        QSqlDatabase::removeDatabase(QStringLiteral("raw-crash"));
        QString error;
        const auto read = PostHistoryStore::readAllQueues(crashed, &error);
        // Read only, SQLite cannot roll it back: refused, said, left as it is.
        QVERIFY(!read && !error.isEmpty());
        QVERIFY(QFileInfo::exists(crashed + journal));
        // Without a crash, that mode is read as any other.
        const auto whole = PostHistoryStore::readAllQueues(db, &error);
        QVERIFY2(whole && whole->lists.size() == 1, qPrintable(error));
        QVERIFY(!whole->lists.first().rows.first().held);
    }

    //! The history as SQLite names it, whatever its name holds, and an access
    //! refused is not a history that is not there.
    void aListedHistoryIsTheOneSqliteOpens()
    {
#ifdef Q_OS_WIN
        QSKIP("POSIX links and permissions");
#else
        QTemporaryDir dir;
        const QString real = dir.filePath(QStringLiteral("real/in"));
        QVERIFY(QDir().mkpath(real));
        const QString odd = dir.filePath(QStringLiteral("real/a ?&#%20é.sqlite"));
        {
            PostHistoryStore store(odd, true);
            HistoryQueueStore adapter(&store);
            PostQueue queue(&adapter, QStringLiteral("queue-A"));
            QVERIFY(queue.submit(makeOptions(QStringLiteral("a")), Origin::Cli, 0).ok());
        }
        QString error;
        auto read = PostHistoryStore::readAllQueues(odd, &error);
        QVERIFY2(read && read->lists.size() == 1, qPrintable(error));
        // "link/..": the folder of what the link leads to, not of the link.
        QVERIFY(QFile::link(real, dir.filePath(QStringLiteral("link"))));
        read = PostHistoryStore::readAllQueues(dir.filePath(
                                                   QStringLiteral("link/../a ?&#%20é.sqlite")),
                                               &error);
        QVERIFY2(read && read->lists.size() == 1, qPrintable(error));
        // Two names: refused, as a session refuses it.
        QCOMPARE(::link(QFile::encodeName(odd).constData(),
                        QFile::encodeName(odd + QStringLiteral(".too")).constData()),
                 0);
        QVERIFY(!PostHistoryStore::readAllQueues(odd, &error));
        QVERIFY(QFile::remove(odd + QStringLiteral(".too")));
        if (::geteuid() == 0)
            return; // reads through any permission
        const QString folder = dir.filePath(QStringLiteral("real"));
        QVERIFY(QFile::setPermissions(folder, QFile::WriteOwner));
        error.clear();
        const bool readShut = PostHistoryStore::readAllQueues(odd, &error).has_value();
        QVERIFY(
            QFile::setPermissions(folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(!readShut && !error.isEmpty());
#endif
    }

    void aHistoryWithoutAQueueIsListedEmptyOrRefused_data()
    {
        QTest::addColumn<QString>("version"); // of the history; "-": no file, "": not one
        QTest::addColumn<QString>("compat");
        QTest::addColumn<bool>("read");
        QTest::newRow("no history") << "-" << "" << true;
        QTest::newRow("older than the queue") << "5" << "" << true;
        QTest::newRow("a version that is none") << "six" << "" << false;
        QTest::newRow("a newer one's alone") << "99" << "" << false;
        QTest::newRow("a newer one's, shared, its queue gone") << "99" << "6" << false;
        QTest::newRow("no database") << "" << "" << false;
    }

    void aHistoryWithoutAQueueIsListedEmptyOrRefused()
    {
        QFETCH(QString, version);
        QFETCH(QString, compat);
        QFETCH(bool, read);
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("other.sqlite"));
        if (version.isEmpty()) {
            QFile file(db);
            QVERIFY(file.open(QIODevice::WriteOnly) && file.write(QByteArray(4096, 'x')) > 0);
        } else if (version != QLatin1String("-")) {
            {
                QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                             QStringLiteral("raw-list"));
                raw.setDatabaseName(db);
                QVERIFY(raw.open());
                QSqlQuery q(raw);
                QVERIFY(q.exec(
                    QStringLiteral("CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value TEXT)")));
                QVERIFY(q.exec(
                    QStringLiteral("INSERT INTO schema_meta VALUES('version','%1')").arg(version)));
                if (!compat.isEmpty())
                    QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('compat','%1')")
                                       .arg(compat)));
            }
            QSqlDatabase::removeDatabase(QStringLiteral("raw-list"));
        }
        const QStringList before = QDir(dir.path()).entryList(QDir::Files);
        QString error;
        const auto lists = PostHistoryStore::readAllQueues(db, &error);
        QCOMPARE(lists.has_value(), read);
        QVERIFY(!read || lists->lists.isEmpty());
        QVERIFY(!read || lists->database.isEmpty() == (version == QLatin1String("-")));
        QCOMPARE(error.isEmpty(), read);
        // Refused for what it is, not for what it lacks.
        QCOMPARE(error.contains(QStringLiteral("written by a newer ngPost")),
                 version == QLatin1String("99") && compat.isEmpty());
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), before); // no file made
    }

    //! A view's look at another owner's lock never takes it, so that a claim
    //! at another instance's start finds it as it is (review 134.1).
    void anOwnerLockIsPeekedWithoutTakingIt()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("history.sqlite"));
        QString id;
        {
            OwnerLock held(db);
            QVERIFY(held.acquire());
            id = held.ownerId();
            QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Alive);
            QVERIFY(held.isHeld()); // still its own
        }
        QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Dead); // no file: nobody
        QFile empty(OwnerLock::lockPath(db, id));
        QVERIFY(empty.open(QIODevice::WriteOnly));
        empty.close();
        QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Unknown); // says nothing
        QVERIFY(QFileInfo::exists(OwnerLock::lockPath(db, id)));         // left as it was
        QCOMPARE(QFileInfo(OwnerLock::lockPath(db, id)).size(), qint64(0));
        QCOMPARE(OwnerLock::peek(db, QStringLiteral("owner-B")), OwnerLock::Vitality::Unknown);
        // Read as QLockFile reads it: its machine by its unique id first, a
        // file of an earlier boot gone (review 136.3). This process's number.
        auto write = [&](const QByteArray &contents) {
            QFile lock(OwnerLock::lockPath(db, id));
            QVERIFY(lock.open(QIODevice::WriteOnly | QIODevice::Truncate));
            lock.write(contents);
            lock.close();
        };
        const QByteArray pid = QByteArray::number(QCoreApplication::applicationPid());
        const QByteArray boot = QSysInfo::bootUniqueId();
        if (!boot.isEmpty()) { // this machine by its name, no unique id written
            const QByteArray here = pid + "\ntst_QueueStoreSqlite\n"
                + QSysInfo::machineHostName().toUtf8() + "\n\n";
            write(here + "an-earlier-boot\n");
            QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Dead);
            write(here + boot + "\n");
            QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Alive);
        }
        const QByteArray mine = pid + "\ntst_QueueStoreSqlite\nanother-host-name\n";
        const QByteArray machine = QSysInfo::machineUniqueId();
        if (!machine.isEmpty()) {
            write(mine + machine + "\n");
            QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Alive); // whatever its name
            write(mine + "not-this-machine\n");
            QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Unknown);
        }
        write(mine); // no id: by its name, another one
        QCOMPARE(OwnerLock::peek(db, id), OwnerLock::Vitality::Unknown);
    }

    //! A history not open yet is not opened by a view's read: nothing is
    //! created nor written for it (review 134.3).
    void aForeignReadNeverOpensTheHistory()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("unopened.sqlite"));
        PostHistoryStore store(db, true);
        QString error;
        QVERIFY(!store.foreignQueues(QStringLiteral("queue-A"), &error));
        QCOMPARE(error, QStringLiteral("the history is not open"));
        QVERIFY(!QFileInfo::exists(db));
        // Opened, then its connection closed: not opened again either (135.3).
        const QStringList before = QSqlDatabase::connectionNames();
        PostHistoryStore opened(dir.filePath(QStringLiteral("opened.sqlite")), true);
        QVERIFY2(opened.initialize(&error), qPrintable(error));
        QString connection;
        for (const QString &name : QSqlDatabase::connectionNames())
            if (!before.contains(name))
                connection = name;
        QVERIFY(!connection.isEmpty());
        QSqlDatabase::database(connection, false).close();
        error.clear();
        QVERIFY(!opened.foreignQueues(QStringLiteral("queue-A"), &error));
        QCOMPARE(error, QStringLiteral("the history is not open"));
        QVERIFY(!QSqlDatabase::database(connection, false).isOpen());
    }

    void aTransferredRunEndsWithItsPostOutcome()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT state FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("posting"));
        QVERIFY(!f.scalar(QStringLiteral("SELECT started_at FROM post_runs WHERE post_id=?"), { a })
                     .isNull());
        f.scalar(QStringLiteral("UPDATE posts SET status='success' WHERE id=?"), { a });
        QVERIFY(f.queue->engineRetire(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("success"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT state FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("terminal"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT end_cause FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("normal"));
    }

    void aFailedPreparationEndsFailedButAResumeKeepsItsStatus()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QVERIFY(f.queue->engineBeginPreparation(
            a,
            { QStringLiteral("g1"), 1, 0, 0, QStringLiteral("/tmp") }));
        QVERIFY(f.queue->engineFailPreparation(a, PrepStep::Compress, QStringLiteral("exit 2")));
        QVERIFY(!f.queue->find(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("failed"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT end_cause FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("technical"));
        QVERIFY(f.scalar(QStringLiteral("SELECT supervision_json FROM post_runs WHERE post_id=?"),
                         { a })
                    .toString()
                    .contains(QStringLiteral("exit 2")));
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("failed"));

        // A resume that fails before transferring keeps what it can resume.
        f.scalar(QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"), { a });
        PersistedQueueOptions o = makeOptions(QStringLiteral("a"));
        o.job.resumeHistoryPostId = a;
        QVERIFY(f.queue->enqueueExisting(a, o, Origin::Resume).ok());
        QVERIFY(f.queue->engineFailPreparation(a, PrepStep::Collect, QStringLiteral("gone")));
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("partial"));
    }

    void aStoppedPreparationIsCancelled()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"), true);
        QVERIFY(f.queue->engineBeginPreparation(
            a,
            { QStringLiteral("g1"), 1, 0, 0, QStringLiteral("/tmp") }));
        QVERIFY(f.queue->engineSetLifecycle(a, Lifecycle::Quiescing, Slot::Preparation));
        QCOMPARE(f.scalar(QStringLiteral("SELECT state FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("preparing")); // nothing was transferred
        QVERIFY(f.queue->engineRetire(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE post_id=?"), { a })
                     .toString(),
                 QStringLiteral("cancelled"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("cancelled"));
    }

    void f1IsRecordedOnceAndKeepsTheEntry()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        QVERIFY(f.queue->engineRecordResult(attempt(a, run)));
        QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Finalizing);
        const auto runValue = [&f, &run](const char *column) {
            return f.scalar(QStringLiteral("SELECT %1 FROM post_runs WHERE run_id=?")
                                .arg(QLatin1String(column)),
                            { run });
        };
        QCOMPARE(runValue("result").toString(), QStringLiteral("success"));
        QCOMPARE(runValue("finalization_state").toString(), QStringLiteral("nzb_pending"));
        QCOMPARE(runValue("state").toString(), QStringLiteral("settling"));
        QCOMPARE(runValue("active_ms").toLongLong(), qint64(5000));
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("success"));
        const auto seconds = [&f, a] {
            return f
                .scalar(QStringLiteral("SELECT active_seconds FROM post_info WHERE post_id=?"),
                        { a })
                .toLongLong();
        };
        QCOMPARE(seconds(), qint64(5));
        // The same acknowledgement again (its answer was lost): nothing doubles.
        QVERIFY(f.queue->engineRecordResult(attempt(a, run)));
        QCOMPARE(seconds(), qint64(5));
        QCOMPARE(runValue("active_ms").toLongLong(), qint64(5000));
        // A contradicting one is refused.
        QVERIFY(!f.queue->engineRecordResult(attempt(a, run, QStringLiteral("failed"))));
        QCOMPARE(runValue("result").toString(), QStringLiteral("success"));
    }

    void f3RetiresButKeepsTheOwnerUntilReleased()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        QVERIFY(!f.queue->engineFinishFinalization(a, run, FinalizationStep::Kind::Complete));
        QVERIFY(f.queue->find(a)); // no F3 without F1
        QVERIFY(f.queue->engineRecordResult(attempt(a, run)));
        QVERIFY(!f.queue->engineReleaseOwnership(a)); // still queued
        QVERIFY(f.queue->engineFinishFinalization(a, run, FinalizationStep::Kind::Complete));
        QVERIFY(!f.queue->find(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 0);
        QCOMPARE(f.scalar(QStringLiteral("SELECT finalization_state FROM post_runs WHERE run_id=?"),
                          { run })
                     .toString(),
                 QStringLiteral("complete"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("owner-A")); // its post actions are not over
        QVERIFY(f.queue->engineReleaseOwnership(a));
        QVERIFY(f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { a }).isNull());
    }

    void aReplacedRunOrAForeignOwnerIsRefused()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        QVERIFY(!f.queue->engineRecordResult(attempt(a, QStringLiteral("an-older-run"))));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-B' WHERE id=?"), { a });
        QVERIFY(!f.queue->engineRecordResult(attempt(a, run)));
        QVERIFY(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE run_id=?"), { run })
                    .isNull());
    }

    void anAbandonKeepsTheFactsAndLeaves()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        f.scalar(QStringLiteral("UPDATE posts SET status='partial' WHERE id=?"), { a });
        QVERIFY(f.queue->engineFinishFinalization(a, run, FinalizationStep::Kind::Abandon));
        QVERIFY(!f.queue->find(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT finalization_state FROM post_runs WHERE run_id=?"),
                          { run })
                     .toString(),
                 QStringLiteral("abandoned"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("partial")); // facts kept, still resumable
    }

    void aKeptRunAddsItsTimeOnce()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        QVERIFY(f.queue->engineKeepForRestart(a, run, 3000, true, false, true));
        const QueueEntry *entry = f.queue->find(a);
        QCOMPARE(entry->lifecycle, Lifecycle::Queued);
        QVERIFY(entry->transferManifestEngaged);
        QVERIFY(entry->runId != run);
        QCOMPARE(f.scalar(QStringLiteral("SELECT active_ms FROM post_runs WHERE run_id=?"), { run })
                     .toLongLong(),
                 qint64(3000));
        QCOMPARE(f.scalar(QStringLiteral("SELECT state FROM post_runs WHERE run_id=?"), { run })
                     .toString(),
                 QStringLiteral("interrupted"));
        // The history total counts it, then the next attempt on top.
        const auto seconds = [&f, a] {
            return f
                .scalar(QStringLiteral("SELECT active_seconds FROM post_info WHERE post_id=?"),
                        { a })
                .toLongLong();
        };
        QCOMPARE(seconds(), qint64(3));
        QVERIFY(f.queue->engineActivate(a));
        QVERIFY(f.queue->engineRecordResult(attempt(a, f.queue->find(a)->runId)));
        QCOMPARE(seconds(), qint64(8));
        // The same keep, for the run that is gone: refused, nothing added.
        QVERIFY(!f.queue->engineKeepForRestart(a, run, 3000, true, false, true));
        QCOMPARE(f.scalar(QStringLiteral("SELECT active_ms FROM post_runs WHERE run_id=?"), { run })
                     .toLongLong(),
                 qint64(3000));
    }

    void aKeepAfterF1IsRefused()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        QVERIFY(f.queue->engineRecordResult(attempt(a, run)));
        QVERIFY(!f.queue->engineKeepForRestart(a, run, 1000, true, false, true));
        QCOMPARE(f.queue->find(a)->runId, run); // still finalizing that run
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=?"), { a })
                     .toInt(),
                 1);
    }

    void eachOperationChecksItsOwnRun()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString first = f.queue->find(a)->runId;
        QVERIFY(f.queue->engineKeepForRestart(a, first, 0, false, false, true));
        const QString second = f.queue->find(a)->runId;
        const quint64 revision = f.queue->find(a)->recipeRevision;
        // Declaring the current run while finalizing the old one fails.
        QueueTransaction tx;
        tx.expectedRuns.insert(a, second);
        tx.expectedRevisions.insert(a, revision);
        tx.finalizations << FinalizationStep{ a, first, FinalizationStep::Kind::Abandon };
        QCOMPARE(f.adapter->commit(tx).error.left(9), QStringLiteral("stale_run"));
        QVERIFY(f.queue->find(a));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 1);
        // A renewal without the run it was issued for fails too...
        QueueTransaction renewal;
        renewal.renewRuns << a;
        renewal.expectedRevisions.insert(a, revision);
        QCOMPARE(f.adapter->commit(renewal).error, QStringLiteral("missing_precondition"));
        // ...and so does an operation that does not say which revision it saw.
        QueueTransaction unrevised;
        unrevised.finalizations << FinalizationStep{ a, second, FinalizationStep::Kind::Abandon };
        QCOMPARE(f.adapter->commit(unrevised).error, QStringLiteral("missing_precondition"));
        // A renewal and the finalization of the same post never go together.
        QueueTransaction both;
        both.expectedRuns.insert(a, second);
        both.expectedRevisions.insert(a, revision);
        both.renewRuns << a;
        both.finalizations << FinalizationStep{ a, second, FinalizationStep::Kind::Abandon };
        QCOMPARE(f.adapter->commit(both).error, QStringLiteral("conflicting_operations"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_runs WHERE post_id=?"), { a })
                     .toInt(),
                 2);
        // So does a command that saw another recipe revision.
        QueueTransaction revised;
        revised.expectedRevisions.insert(a, f.queue->find(a)->recipeRevision + 1);
        revised.finalizations << FinalizationStep{ a, second, FinalizationStep::Kind::Abandon };
        QVERIFY(!f.adapter->commit(revised).ok());
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 1);
    }

    void aFailingFinalizationLeavesNoResult()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        QueueTransaction tx;
        tx.results << attempt(a, run);
        tx.finalizations << FinalizationStep{ 4242,
                                              QStringLiteral("nowhere"),
                                              FinalizationStep::Kind::Complete };
        QVERIFY(!f.adapter->commit(tx).ok());
        QVERIFY(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE run_id=?"), { run })
                    .isNull());
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("queued"));
    }

    void aDeadOwnersQueueIsClaimedInOrder()
    {
        Fixture f;
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        QVERIFY(f.queue->move({ b }, 0, f.queue->view()).ok());
        QVERIFY(f.queue->engineActivate(a));
        QVERIFY(f.queue->postNow(b, f.queue->view()).ok());
        f.store->setOwnerId(QStringLiteral("owner-C"));
        PostQueue session(f.adapter.get(), QStringLiteral("owner-C"));
        const qint64 c = session.submit(makeOptions(QStringLiteral("c")), Origin::Quick)
                             .postIds.value(0);
        QString error;
        QCOMPARE(f.store->claimQueue(QStringLiteral("queue-A"),
                                     QStringLiteral("owner-A"),
                                     QStringLiteral("owner-C"),
                                     QStringLiteral("owner-C"),
                                     Domain::Session,
                                     &error),
                 2);
        QVERIFY(session.load());
        QCOMPARE(session.order(), (QList<qint64>{ c, a, b }));
        QVERIFY(session.intent().isNull()); // a restored "post now" is abandoned
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("owner-C"));
        QCOMPARE(f.scalar(
                      QStringLiteral("SELECT COUNT(*) FROM post_queue WHERE queue_id='queue-A'"))
                     .toInt(),
                 0);
    }

    //! An owner id of the right shape whose ngPost is gone: its lock taken,
    //! then let go.
    static QString deadOwner(const QString &db)
    {
        OwnerLock gone(db);
        return gone.acquire() ? gone.ownerId() : QString();
    }

    //! Every set not discarded, of any post and owner, is what the temporary
    //! space holds; a discarded one is not (lot C6.7). Its size is known once
    //! verified only: a partial one says it is unknown, not 0 (review 66b.7).
    void heldSetsAreEverySetNotDiscarded()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("a"), true);
        const qint64 b = f.add(QStringLiteral("b"), true);
        int generation = 0;
        for (const auto &[post, id] : { std::pair<qint64, QString>{ a, QStringLiteral("set-a1") },
                                        std::pair<qint64, QString>{ a, QStringLiteral("set-a2") },
                                        std::pair<qint64, QString>{ b, QStringLiteral("set-b") } })
            QVERIFY2(f.store->createArtifactSet({ id,
                                                  post,
                                                  f.queue->find(post)->runId,
                                                  ++generation,
                                                  0,
                                                  QStringLiteral("/r-%1").arg(id),
                                                  QStringLiteral("/r-%1/a").arg(id),
                                                  {} },
                                                &error),
                     qPrintable(error));
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET state='verified', bytes=123 WHERE "
                                "artifact_set_id='set-b'"));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-B' WHERE id=?"), { b });
        QVERIFY2(f.store->discardArtifactSet(a, QStringLiteral("set-a1"), &error),
                 qPrintable(error));
        const auto held = f.store->heldArtifactSets(&error);
        QVERIFY2(held, qPrintable(error));
        QCOMPARE(held->size(), 2);
        QCOMPARE(held->at(0).setId, QStringLiteral("set-a2"));
        QVERIFY(!held->at(0).bytes); // still preparing: unknown, never 0
        QCOMPARE(held->at(1).setId, QStringLiteral("set-b"));
        QCOMPARE(held->at(1).bytes, std::optional<qint64>(123));
        QCOMPARE(held->at(1).ownerId, QStringLiteral("owner-B"));
        QCOMPARE(held->at(1).root, QStringLiteral("/r-set-b"));
    }

    //! The lots of owners gone, found at one start, come in together, the
    //! oldest first (its first entry), each in its own order (§5.1, C6.6b).
    void lotsFoundTogetherComeInOldestFirst()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        // Two owners gone, the one whose id sorts first holding the newer lot.
        QString first = deadOwner(db);
        QString second = deadOwner(db);
        if (second < first)
            std::swap(first, second);
        PostQueue newer(f.adapter.get(), QStringLiteral("queue-N"));
        PostQueue older(f.adapter.get(), QStringLiteral("queue-O"));
        const qint64 n1 = newer.submit(makeOptions(QStringLiteral("n1")), Origin::Quick)
                              .postIds.value(0);
        const qint64 o1 = older.submit(makeOptions(QStringLiteral("o1")), Origin::Quick)
                              .postIds.value(0);
        const qint64 o2 = older.submit(makeOptions(QStringLiteral("o2")), Origin::Quick)
                              .postIds.value(0);
        QVERIFY(n1 > 0 && o1 > 0 && o2 > 0);
        f.scalar(QStringLiteral("UPDATE post_queue SET enqueued_at='2026-01-02T00:00:00' WHERE "
                                "queue_id='queue-N'"));
        f.scalar(QStringLiteral("UPDATE post_queue SET enqueued_at='2026-01-01T00:00:00' WHERE "
                                "queue_id='queue-O'"));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"), { first, n1 });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=? WHERE id IN (?, ?)"),
                 { second, o1, o2 });
        PostHistoryStore claimant(db, true);
        QString error;
        QVERIFY2(claimant.initialize(&error), qPrintable(error));
        OwnerLock self(claimant.databaseFile());
        QVERIFY2(self.acquire(&error), qPrintable(error));
        claimant.setOwnerId(self.ownerId());
        const orphanclaims::Result claimed = orphanclaims::claim(claimant,
                                                                 claimant.databaseFile(),
                                                                 QStringLiteral("queue-S"),
                                                                 Domain::Session);
        QVERIFY2(claimed.error.isEmpty(), qPrintable(claimed.error));
        QCOMPARE(claimed.queues, 2);
        HistoryQueueStore adapter(&claimant);
        PostQueue session(&adapter, QStringLiteral("queue-S"));
        QVERIFY(session.load());
        QCOMPARE(session.order(Domain::Session), (QList<qint64>{ o1, o2, n1 }));
    }

    //! The command line's edits of the queues left behind (lot C8c): a post
    //! moved in its own list, posts dropped, the rest and its order kept; or,
    //! when anything asked cannot be done, nothing changed, owners included.
    void aLeftQueueIsChangedWholeOrNotAtAll()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const auto left = [&](const QString &queueId, const QStringList &names) {
            PostQueue queue(f.adapter.get(), queueId);
            QList<qint64> ids;
            for (const QString &name : names)
                ids << queue.submit(makeOptions(name), Origin::Cli).postIds.value(0);
            return ids;
        };
        const QList<qint64> a = left(QStringLiteral("queue-1"), { "a", "b", "c", "d", "e" });
        const QList<qint64> r = left(QStringLiteral("queue-2"), { "running" });
        const QList<qint64> u = left(QStringLiteral("queue-3"), { "u1", "u2" });
        f.scalar(QStringLiteral("INSERT INTO post_queue_orders VALUES('queue-1', 'deferred', 4)"));
        f.scalar(QStringLiteral(
                     "UPDATE post_queue SET restore_state='deferred', position=position-3 "
                     "WHERE post_id IN (?, ?)"),
                 { a.at(3), a.at(4) });
        const QString file = f.store->databaseFile();
        const QString gone = deadOwner(file);
        const QString gone2 = deadOwner(file);
        OwnerLock running(file);
        QVERIFY(running.acquire());
        const auto give = [&f](const QList<qint64> &posts, const QVariant &owner) {
            for (const qint64 id : posts)
                f.scalar(QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"), { owner, id });
        };
        give(a, gone);
        give({ a.at(1) }, gone2); // two owners gone, one post nobody's
        give({ a.at(2) }, QVariant());
        give(r, running.ownerId());
        give({ u.at(0) }, gone);
        give({ u.at(1) }, QStringLiteral("")); // no owner's id
        const auto state = [&f] {
            return f
                .scalar(QStringLiteral(
                    "SELECT group_concat(x, ' ') FROM (SELECT q.queue_id || ':' || "
                    "q.restore_state || ':' || q.position || ':' || q.post_id || ':' || "
                    "COALESCE(p.owner_id, '-') AS x FROM post_queue q JOIN posts p ON "
                    "p.id=q.post_id ORDER BY q.post_id)"))
                .toString();
        };
        const auto order = [&f](const char *list) {
            return f
                .scalar(QStringLiteral("SELECT group_concat(post_id) FROM (SELECT post_id FROM "
                                       "post_queue WHERE queue_id='queue-1' AND "
                                       "restore_state=? ORDER BY position)"),
                        { QLatin1String(list) })
                .toString();
        };
        const auto ids = [](const QList<qint64> &posts) {
            QStringList text;
            for (const qint64 id : posts)
                text << QString::number(id);
            return text.join(QLatin1Char(','));
        };
        using Refusal = QueueEditReport::Refusal;
        using Reason = QueueEditReport::Reason;
        const QString before = state();
        QVERIFY(!before.isEmpty());

        // Refused, the first posts asked being fine.
        QueueEditReport said = orphanclaims::edit(file, { false, false, { a.at(0), 999 }, 0 });
        QCOMPARE(said.refusal, Refusal::UnknownPost);
        QCOMPARE(said.post, qint64(999));
        said = orphanclaims::edit(file, { false, false, { a.at(0), r.at(0) }, 0 });
        QCOMPARE(said.refusal, Refusal::QueueLeft);
        QCOMPARE(said.post, r.at(0));
        QCOMPARE(said.left.value(0).reason, Reason::Alive);
        said = orphanclaims::edit(file, { true, false, { u.at(0) }, 1 }); // there already
        QCOMPARE(said.refusal, Refusal::QueueLeft);
        QCOMPARE(said.left.value(0).reason, Reason::Unknown);
        said = orphanclaims::edit(file, { true, false, { a.at(4) }, 3 }); // two set aside
        QCOMPARE(said.refusal, Refusal::NoSuchPlace);
        QCOMPARE(said.listSize, 2);
        said = orphanclaims::edit(file, { true, false, { a.at(1) }, 2 }); // there already
        QCOMPARE(said.refusal, Refusal::None);
        QCOMPARE(said.from, 2);
        // An owner's id and a line end: no owner's id, whatever lock it names.
        give({ u.at(1) }, gone2 + QLatin1Char('\n'));
        said = orphanclaims::edit(file, { false, false, { u.at(0) }, 0 });
        QCOMPARE(said.refusal, Refusal::QueueLeft);
        QCOMPARE(said.left.value(0).reason, Reason::Unknown);
        give({ u.at(1) }, QStringLiteral(""));
        QCOMPARE(state(), before);

        // Moved within its list, the other one left alone; its queue left
        // behind again, whole, by one owner.
        said = orphanclaims::edit(file, { true, false, { a.at(2) }, 1 });
        QCOMPARE(said.refusal, Refusal::None);
        QCOMPARE(said.from, 3);
        QCOMPARE(order("session"), ids({ a.at(2), a.at(0), a.at(1) }));
        QCOMPARE(order("deferred"), ids({ a.at(3), a.at(4) }));
        said = orphanclaims::edit(file, { true, false, { a.at(3) }, 2 });
        QCOMPARE(order("deferred"), ids({ a.at(4), a.at(3) }));
        QCOMPARE(f.scalar(QStringLiteral("SELECT order_revision FROM post_queue_orders WHERE "
                                         "queue_id='queue-1' AND restore_state='deferred'"))
                     .toInt(),
                 5);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(DISTINCT owner_id) FROM posts WHERE id IN "
                                         "(SELECT post_id FROM post_queue WHERE "
                                         "queue_id='queue-1')"))
                     .toInt(),
                 1);

        // Dropped by id: the lists close up, one left empty goes.
        said = orphanclaims::edit(file, { false, false, { a.at(4), a.at(0), a.at(3) }, 0 });
        QCOMPARE(said.refusal, Refusal::None);
        QCOMPARE(said.removed.size(), 3);
        QVERIFY(said.left.isEmpty() && said.resumable.isEmpty() && said.recovering.isEmpty());
        QCOMPARE(order("session"), ids({ a.at(2), a.at(1) }));
        QCOMPARE(f.scalar(QStringLiteral("SELECT MAX(position) FROM post_queue WHERE "
                                         "queue_id='queue-1'"))
                     .toInt(),
                 1);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue_orders WHERE "
                                         "queue_id='queue-1'"))
                     .toInt(),
                 1);
        QCOMPARE(f.scalar(QStringLiteral("SELECT status || COALESCE(owner_id, '') FROM posts "
                                         "WHERE id=?"),
                          { a.at(0) })
                     .toString(),
                 QStringLiteral("cancelled"));

        // All of them: the queues left behind, never one held or untold.
        said = orphanclaims::edit(file, { false, true, {}, 0 });
        QCOMPARE(said.refusal, Refusal::None);
        QCOMPARE(said.removed, (QList<qint64>{ a.at(2), a.at(1) }));
        QCOMPARE(said.left.size(), 2);
        QCOMPARE(said.left.at(0).queueId, QStringLiteral("queue-2"));
        QCOMPARE(said.left.at(0).reason, Reason::Alive);
        QCOMPARE(said.left.at(1).reason, Reason::Unknown);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue")).toInt(), 3);
    }

    //! What a post dropped from a queue left behind had sent stays: its
    //! articles, its result, its archives; what is to recover is left to the
    //! next start, which takes it (lot C8c).
    void aDroppedPostKeepsWhatItDid()
    {
        Fixture f;
        const qint64 sending = f.add(QStringLiteral("sending"));
        const qint64 again = f.add(QStringLiteral("again"));
        const qint64 bare = f.add(QStringLiteral("bare"));
        const qint64 sent = f.add(QStringLiteral("sent"), true);
        const qint64 whole = f.add(QStringLiteral("whole"));
        const qint64 tool = f.add(QStringLiteral("tool"), true);
        const qint64 away = f.add(QStringLiteral("away"), true);
        const QString file = f.store->databaseFile();
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=?"), { deadOwner(file) });
        const auto set = [&f](qint64 post, const char *posts, const char *runs) {
            f.scalar(QStringLiteral("UPDATE posts SET %1 WHERE id=?").arg(QLatin1String(posts)),
                     { post });
            f.scalar(
                QStringLiteral("UPDATE post_runs SET %1 WHERE post_id=?").arg(QLatin1String(runs)),
                { post });
        };
        for (const qint64 post : { sending, again, sent }) {
            f.scalar(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                    "size_bytes, total_articles, status) VALUES(?, 1, '/f', 100, "
                                    "2, 'posting')"),
                     { post });
            f.scalar(QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                    "SELECT id, 1, 'posted', 'one@x' FROM post_files WHERE "
                                    "post_id=?"),
                     { post });
        }
        f.scalar(QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) SELECT "
                                "id, 2, 'posting', 'two@x' FROM post_files WHERE post_id=?"),
                 { sending });
        set(sending, "status='posting'", "state='posting'");
        set(again, "status='partial'", "state='queued'");
        set(bare, "status='posting'", "state='posting'");
        set(sent,
            "status='success'",
            "state='settling', result='success', result_recorded=1, end_cause='normal', "
            "finalization_state='nzb_pending'");
        set(whole,
            "status='success'",
            "state='terminal', result='success', result_recorded=1, end_cause='normal', "
            "finalization_state='complete'");
        const auto prepared = [&f](qint64 post, const char *state, const char *toolState) {
            f.scalar(QStringLiteral(
                         "INSERT INTO post_artifact_sets(artifact_set_id, post_id, created_by_run, "
                         "generation, recipe_revision, state, tool_state, retention_known, root, "
                         "created_at) SELECT 'set-' || post_id, post_id, run_id, 1, 0, ?, ?, 1, "
                         "'/r' || post_id, 'now' FROM post_queue WHERE post_id=?"),
                     { QLatin1String(state), QLatin1String(toolState), post });
        };
        prepared(sent, "verified", "stopped_verified");
        prepared(tool, "preparing", "running");
        prepared(away, "preparing", "idle");
        f.scalar(QStringLiteral("INSERT INTO post_source_moves(post_id, run_id, artifact_set_id, "
                                "sequence, source_path, staged_path, native_identity_json, state) "
                                "SELECT post_id, created_by_run, artifact_set_id, 0, '/s', "
                                "'/r/a/s', '{}', 'moved' FROM post_artifact_sets WHERE post_id=?"),
                 { away });
        const auto places = [&f](qint64 post) {
            return f
                .scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE post_id=? "
                                       "AND role='nzb' AND released_at IS NULL"),
                        { post })
                .toInt();
        };
        QCOMPARE(places(tool), 1);

        const QueueEditReport said = orphanclaims::edit(file, { false, true, {}, 0 });
        QVERIFY2(said.refusal == QueueEditReport::Refusal::None, qPrintable(said.error));
        QCOMPARE(said.removed.size(), 7);
        QCOMPARE(said.resumable, (QList<qint64>{ sending, again }));
        QCOMPARE(said.withoutNzb, QList<qint64>{ sent });
        QCOMPARE(said.recovering, (QList<qint64>{ sent, tool, away }));

        const auto facts = [&f](qint64 post) {
            return f
                .scalar(QStringLiteral(
                            "SELECT p.status || ' ' || r.state || ' ' || r.result || ' ' || "
                            "r.end_cause || ' ' || r.finalization_state FROM posts p JOIN "
                            "post_runs r ON r.post_id=p.id WHERE p.id=?"),
                        { post })
                .toString();
        };
        QCOMPARE(facts(sending), QStringLiteral("resumable terminal interrupted abandon none"));
        QCOMPARE(facts(again), QStringLiteral("partial terminal cancelled abandon none"));
        QCOMPARE(facts(bare), QStringLiteral("cancelled terminal interrupted abandon none"));
        QCOMPARE(facts(sent), QStringLiteral("success terminal success normal abandoned"));
        QCOMPARE(facts(whole), QStringLiteral("success terminal success normal complete"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT group_concat(a.status || a.msg_id) FROM "
                                         "post_articles a JOIN post_files f ON f.id=a.file_id "
                                         "WHERE f.post_id=?"),
                          { sending })
                     .toString(),
                 QStringLiteral("postedone@x,unknowntwo@x"));
        QCOMPARE(places(sending), 0);
        for (const qint64 post : { sent, tool, away })
            QCOMPARE(places(post), 1);

        // The next start takes those, and only those.
        PostHistoryStore next(file, true);
        QString error;
        QVERIFY2(next.initialize(&error), qPrintable(error));
        OwnerLock self(next.databaseFile());
        QVERIFY(self.acquire());
        next.setOwnerId(self.ownerId());
        const orphanclaims::Result claimed = orphanclaims::claim(next,
                                                                 next.databaseFile(),
                                                                 QStringLiteral("queue-S"),
                                                                 Domain::Session);
        QVERIFY2(claimed.error.isEmpty(), qPrintable(claimed.error));
        QCOMPARE(claimed.queues, 0);
        QCOMPARE(next.postsToRecover(&error).value_or(QList<qint64>()),
                 (QList<qint64>{ sent, tool, away }));
    }

    //! A queue a newer ngPost left is not changed; nor is a history gone
    //! since it was read, or older than the queue, made or migrated (C8c).
    void aLeftQueueEditNeverMakesNorMigratesAHistory()
    {
        Fixture f;
        const qint64 newer = f.add(QStringLiteral("newer"));
        const qint64 beside = f.add(QStringLiteral("beside"));
        const QString file = f.store->databaseFile();
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=?"), { deadOwner(file) });
        f.scalar(QStringLiteral("UPDATE posts SET min_schema=7 WHERE id=?"), { newer });
        f.scalar(QStringLiteral("UPDATE schema_meta SET value='7' WHERE key='version'"));
        f.scalar(QStringLiteral("INSERT OR REPLACE INTO schema_meta VALUES('compat', '6')"));
        QueueEditReport said = orphanclaims::edit(file, { false, false, { beside }, 0 });
        QCOMPARE(said.refusal, QueueEditReport::Refusal::QueueLeft);
        QCOMPARE(said.left.value(0).reason, QueueEditReport::Reason::Newer);
        said = orphanclaims::edit(file, { false, true, {}, 0 });
        QCOMPARE(said.refusal, QueueEditReport::Refusal::None);
        QVERIFY(said.removed.isEmpty());
        QCOMPARE(said.left.size(), 1);

        const QString absent = f.dir.filePath(QStringLiteral("absent.sqlite"));
        said = orphanclaims::edit(absent, { false, true, {}, 0 });
        QCOMPARE(said.refusal, QueueEditReport::Refusal::History);
        QVERIFY(!said.error.isEmpty());
        QVERIFY(!QFileInfo::exists(absent));
        // Emptied, as one another program would have just made.
        QFile hollow(absent);
        QVERIFY(hollow.open(QIODevice::WriteOnly));
        hollow.close();
        said = orphanclaims::edit(absent, { false, true, {}, 0 });
        QCOMPARE(said.refusal, QueueEditReport::Refusal::History);
        PostHistoryStore probe(absent);
        probe.openExistingOnly();
        QVERIFY(!probe.initialize());

#ifndef Q_OS_WIN
        // A link put where the history read was: another file, never changed,
        // not even in how it is written or who may read it.
        const QString link = f.dir.filePath(QStringLiteral("link.sqlite"));
        const auto open = QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup;
        QVERIFY(QFile::link(file, link) && QFile::setPermissions(file, open));
        said = orphanclaims::edit(link, { false, true, {}, 0 });
        QCOMPARE(said.refusal, QueueEditReport::Refusal::History);
        QVERIFY2(said.error.contains(QStringLiteral("lock_space_mismatch")),
                 qPrintable(said.error));
        QVERIFY(QFile::permissions(file).testFlag(QFile::ReadGroup));
#endif

        // Of this schema, but not whole yet: the next ngPost completes it.
        Fixture early;
        QVERIFY(early.add(QStringLiteral("early")) > 0);
        const QString old = early.store->databaseFile();
        early.scalar(QStringLiteral("DROP INDEX idx_posts_min_schema"));
        early.store->closeConnection();
        said = orphanclaims::edit(old, { true, false, { 1 }, 1 });
        QCOMPARE(said.refusal, QueueEditReport::Refusal::History);
        QCOMPARE(early
                     .scalar(QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE "
                                            "name='idx_posts_min_schema'"))
                     .toInt(),
                 0);
    }

    //! Asked for everything, what gone owners set aside comes too, each list
    //! by its first post, in one go; a list held stays where it is (lot C8d).
    void everythingLeftComesInOldestFirst()
    {
        Fixture f;
        const auto left = [&](const QString &queueId, const char *name) {
            PostQueue queue(f.adapter.get(), queueId);
            queue.load();
            return queue.submit(makeOptions(QLatin1String(name)), Origin::Cli).postIds.value(0);
        };
        const qint64 n1 = left(QStringLiteral("queue-N"), "n1");
        const qint64 aside = left(QStringLiteral("queue-N"), "aside");
        const qint64 aside2 = left(QStringLiteral("queue-N"), "aside2");
        const qint64 o1 = left(QStringLiteral("queue-O"), "o1");
        const qint64 held = left(QStringLiteral("queue-R"), "held");
        const QString file = f.store->databaseFile();
        OwnerLock running(file);
        QVERIFY(running.acquire());
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=?"), { deadOwner(file) });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"),
                 { running.ownerId(), held });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"), { deadOwner(file), o1 });
        f.scalar(QStringLiteral("INSERT INTO post_queue_orders VALUES('queue-N', 'deferred', 0)"));
        f.scalar(QStringLiteral(
                     "UPDATE post_queue SET restore_state='deferred', position=position-1 "
                     "WHERE post_id IN (?, ?)"),
                 { aside, aside2 });
        const auto queuedAt = [&f](qint64 post, const char *when) {
            f.scalar(QStringLiteral("UPDATE post_queue SET enqueued_at=? WHERE post_id=?"),
                     { QLatin1String(when), post });
        };
        queuedAt(aside, "2026-01-01T00:00:00");
        queuedAt(o1, "2026-01-02T00:00:00");
        queuedAt(n1, "2026-01-03T00:00:00");
        queuedAt(aside2, "2026-01-04T00:00:00");
        f.scalar(QStringLiteral("INSERT INTO post_queue_intents(intent_id, queue_id, "
                                "target_post_id, target_recipe_revision, active_run_id, state, "
                                "created_at) SELECT 'i', 'queue-O', post_id, recipe_revision, "
                                "run_id, 'pending', '2026' FROM post_queue WHERE post_id=?"),
                 { o1 });

        PostHistoryStore next(file, true);
        QString error;
        QVERIFY2(next.initialize(&error), qPrintable(error));
        OwnerLock self(next.databaseFile());
        QVERIFY(self.acquire());
        next.setOwnerId(self.ownerId());
        const orphanclaims::Result claimed = orphanclaims::claimEverything(next,
                                                                           next.databaseFile(),
                                                                           QStringLiteral("own"));
        QVERIFY2(claimed.error.isEmpty(), qPrintable(claimed.error));
        QCOMPARE(claimed.posts, (QList<qint64>{ aside, aside2, o1, n1 }));
        QCOMPARE(claimed.queues, 2);
        QCOMPARE(claimed.abandonedIntents, 1); // never replayed
        QCOMPARE(claimed.left.size(), 1);
        QCOMPARE(claimed.left.first().queueId, QStringLiteral("queue-R"));
        QCOMPARE(claimed.left.first().reason, QueueEditReport::Reason::Alive);
        HistoryQueueStore adapter(&next);
        PostQueue session(&adapter, QStringLiteral("own"));
        QVERIFY(session.load());
        QCOMPARE(session.order(Domain::Session), claimed.posts);
        QCOMPARE(session.order(Domain::Deferred), QList<qint64>());
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue_orders")).toInt(), 2);
        QVERIFY(next.postStatuses({ n1, 999 }, &error).value().size() == 1);
    }

    //! The queue engine's start normalizes only posts out of any queue that
    //! are nobody's, and, when asked, this session's: never another owner's,
    //! never a queued one (C6.6b).
    void startUpNormalizesOnlyWhatItAcquires()
    {
        Fixture f;
        QString error;
        const qint64 queued = f.add(QStringLiteral("queued"));
        const qint64 own = f.add(QStringLiteral("own"));
        const qint64 nobody = f.add(QStringLiteral("nobody"));
        const qint64 other = f.add(QStringLiteral("other"));
        QVERIFY(
            f.queue->remove({ own, nobody, other }, RemovePolicy::Default, f.queue->view()).ok());
        f.scalar(QStringLiteral("UPDATE posts SET status='posting'"));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-A' WHERE id IN (?, ?)"),
                 { own, queued });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=?"), { nobody });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-B' WHERE id=?"), { other });
        f.scalar(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                "size_bytes, total_articles, status) VALUES(?, 1, '/m/own.bin', "
                                "100, 1, 'posting')"),
                 { own });
        f.scalar(QStringLiteral("INSERT INTO post_articles(file_id, part, status) SELECT id, 1, "
                                "'posting' FROM post_files WHERE post_id=?"),
                 { own });
        auto status = [&f](qint64 post) {
            return f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { post })
                .toString();
        };
        // A command line run, before it has any session: only what nobody holds.
        {
            PostHistoryStore classic(f.dir.filePath(QStringLiteral("history.sqlite")), true);
            QVERIFY2(classic.normalizeAcquiredPosts(false, &error), qPrintable(error));
            QVERIFY(!classic.normalizeAcquiredPosts(true, &error)); // nothing of its own
        }
        QCOMPARE(status(nobody), QStringLiteral("cancelled"));
        QCOMPARE(status(own), QStringLiteral("posting"));
        // A start that acquired its own: those too, the queued one left to its
        // restoration, another owner's never.
        QVERIFY2(f.store->normalizeAcquiredPosts(true, &error), qPrintable(error));
        QCOMPARE(status(own), QStringLiteral("resumable"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT a.status FROM post_articles a JOIN post_files f "
                                         "ON f.id=a.file_id WHERE f.post_id=?"),
                          { own })
                     .toString(),
                 QStringLiteral("unknown"));
        QCOMPARE(status(queued), QStringLiteral("posting"));
        QCOMPARE(status(other), QStringLiteral("posting"));
    }

    void aClaimTakesOnlyWhatTheDeadOwnerStillHolds()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const qint64 a = f.add(QStringLiteral("a"));
        const qint64 b = f.add(QStringLiteral("b"));
        PostQueue other(f.adapter.get(), QStringLiteral("queue-B"));
        const qint64 c = other.submit(makeOptions(QStringLiteral("c")), Origin::Quick)
                             .postIds.value(0);
        QVERIFY(c > 0);
        f.scalar(QStringLiteral("UPDATE post_queue SET restore_state='deferred' WHERE post_id=?"),
                 { b });
        PostHistoryStore claimant(db, true);
        claimant.setOwnerId(QStringLiteral("owner-C"));
        QString error;
        auto claim = [&](const QString &to, Domain domain) {
            return claimant.claimQueue(QStringLiteral("queue-A"),
                                       QStringLiteral("owner-A"),
                                       QStringLiteral("queue-C"),
                                       to,
                                       domain,
                                       &error);
        };
        QCOMPARE(claim(QStringLiteral("owner-D"), Domain::Session), -1); // not its session
        // Into a queue of another session's entries: never.
        QCOMPARE(claimant.claimQueue(QStringLiteral("queue-A"),
                                     QStringLiteral("owner-A"),
                                     QStringLiteral("queue-B"),
                                     QStringLiteral("owner-C"),
                                     Domain::Session,
                                     &error),
                 -1);
        QVERIFY2(error.startsWith(QStringLiteral("claim_conflict")), qPrintable(error));
        // An entry someone else holds now: nothing of the lot is taken.
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-Z' WHERE id=?"), { a });
        QCOMPARE(claim(QStringLiteral("owner-C"), Domain::Session), -1);
        QVERIFY2(error.startsWith(QStringLiteral("claim_conflict")), qPrintable(error));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue WHERE "
                                         "queue_id='queue-A'"))
                     .toInt(),
                 2);
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-A' WHERE id=?"), { a });
        QCOMPARE(claim(QStringLiteral("owner-C"), Domain::Session), 2);
        HistoryQueueStore adapter(&claimant);
        PostQueue restored(&adapter, QStringLiteral("queue-C"));
        QVERIFY(restored.load());
        QCOMPARE(restored.order(Domain::Session), QList<qint64>{ a });
        QCOMPARE(restored.order(Domain::Deferred), QList<qint64>{ b }); // deferred, still
        auto ownerOf = [&f](qint64 post) {
            return f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { post })
                .toString();
        };
        QCOMPARE(ownerOf(a), QStringLiteral("owner-C"));
        QCOMPARE(ownerOf(b), QStringLiteral("owner-C"));
        QCOMPARE(ownerOf(c), QStringLiteral("owner-A")); // another lot of the same owner
        QCOMPARE(claimant.queuesOwnedBy(QStringLiteral("owner-A")).value_or(QStringList()),
                 QStringList{ QStringLiteral("queue-B") });
        // Claimed "never restored": its session entries are deferred too.
        QCOMPARE(claimant.claimQueue(QStringLiteral("queue-B"),
                                     QStringLiteral("owner-A"),
                                     QStringLiteral("queue-C"),
                                     QStringLiteral("owner-C"),
                                     Domain::Deferred,
                                     &error),
                 1);
        QVERIFY(restored.load());
        QCOMPARE(restored.order(Domain::Deferred), (QList<qint64>{ b, c }));
    }

    void orphanJournalsFollowTheClaim()
    {
        Fixture f;
        // A preparation left behind by its failure: let go by its session.
        const qint64 kept = f.add(QStringLiteral("kept"), true);
        QString error;
        QVERIFY(f.queue->engineBeginPreparation(
            kept,
            { QStringLiteral("set-o"), 1, 0, 0, QStringLiteral("/r") }));
        QVERIFY(f.store->createArtifactSet({ QStringLiteral("set-o"),
                                             kept,
                                             f.queue->find(kept)->runId,
                                             1,
                                             0,
                                             QStringLiteral("/r"),
                                             QStringLiteral("/r/o"),
                                             {} },
                                           &error));
        QVERIFY(f.queue->engineFailPreparation(kept, PrepStep::Compress, QStringLiteral("cut")));
        // Its set still to go keeps it this session's (review 66d.5); nobody's
        // here, as an earlier build left it.
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { kept }).toString(),
            QStringLiteral("owner-A"));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=?"), { kept });
        // Retired by F3, its owner gone before its local work ended.
        const qint64 retired = f.add(QStringLiteral("retired"));
        QVERIFY(f.queue->engineActivate(retired));
        const QString run = f.queue->find(retired)->runId;
        QVERIFY(f.queue->engineRecordResult(attempt(retired, run)));
        QVERIFY(f.queue->engineFinishFinalization(retired, run, FinalizationStep::Kind::Complete));
        const qint64 queued = f.add(QStringLiteral("queued"));
        auto ownerOf = [&f](qint64 post) {
            return f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { post });
        };
        auto livePlaces = [&f](qint64 post) {
            return f
                .scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE post_id=? "
                                       "AND released_at IS NULL AND role<>'workspace'"),
                        { post })
                .toInt();
        };
        QVERIFY(ownerOf(kept).isNull());
        QCOMPARE(ownerOf(retired).toString(), QStringLiteral("owner-A"));
        QVERIFY(livePlaces(retired) > 0);
        PostHistoryStore claimant(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        claimant.setOwnerId(QStringLiteral("owner-C"));
        // owner-A gone: nothing of it is still to recover out of its queue;
        // its retired post is nobody's, and lets its places go.
        QCOMPARE(claimant.claimOrphanPosts(QStringLiteral("owner-A"),
                                           QStringLiteral("owner-C"),
                                           &error),
                 0);
        QVERIFY(ownerOf(retired).isNull());
        QCOMPARE(livePlaces(retired), 0);
        QCOMPARE(ownerOf(queued).toString(), QStringLiteral("owner-A")); // its queue apart
        // What no session holds but is still to recover: taken once.
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-C"), &error), 1);
        QCOMPARE(ownerOf(kept).toString(), QStringLiteral("owner-C"));
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-C"), &error), 0);
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-D"), &error), -1);
    }

    //! Taken out before any transfer, a post keeps its owner while what it
    //! prepared is still to go, so that it is cleaned at once or at the next
    //! start, never forgotten; what keepRar keeps lets it go, unless its
    //! prepared archives are asked to go too (review 66d.5).
    void aPostTakenOutKeepsItsOwnerUntilItsSetIsCleaned()
    {
        Fixture f;
        QString error;
        auto ownerOf = [&f](qint64 post) {
            return f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { post });
        };
        auto prepared = [&f](const QString &name, bool keepRar) {
            PersistedQueueOptions o = makeOptions(name, true);
            o.job.keepRar = keepRar;
            const qint64 id = f.queue->submit(o, Origin::Quick).postIds.value(0);
            const QString set = QStringLiteral("set-") + name;
            const QString root = QStringLiteral("/r-") + name;
            if (!f.queue->engineBeginPreparation(id, { set, 1, 0, 0, root })
                || !f.queue->engineRecordPrepared(id, { set, 1, 0, 500, root }))
                return qint64(0);
            return id;
        };
        const qint64 plain = prepared(QStringLiteral("plain"), false);
        const qint64 kept = prepared(QStringLiteral("kept"), true);
        const qint64 asked = prepared(QStringLiteral("asked"), true);
        QVERIFY(plain && kept && asked);
        QVERIFY(f.queue->remove({ plain, kept }, RemovePolicy::Default, f.queue->view()).ok());
        QVERIFY(f.queue->remove({ asked }, RemovePolicy::DiscardPreparedArchives, f.queue->view())
                    .ok());
        QCOMPARE(ownerOf(plain).toString(), QStringLiteral("owner-A"));
        QCOMPARE(f.store->cleanableSets(plain, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList{ QStringLiteral("set-plain") });
        QVERIFY(ownerOf(kept).isNull()); // keepRar keeps it: nothing to clean
        QCOMPARE(f.store->cleanableSets(kept, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList());
        QCOMPARE(ownerOf(asked).toString(), QStringLiteral("owner-A"));
        QCOMPARE(f.store->cleanableSets(asked, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList{ QStringLiteral("set-asked") });
        // Its set gone, it is let go.
        QVERIFY(f.store->discardArtifactSet(plain, QStringLiteral("set-plain"), &error));
        bool released = false;
        QVERIFY2(f.store->releaseIfRecovered(plain, &released, &error), qPrintable(error));
        QVERIFY(released);
        QVERIFY(ownerOf(plain).isNull());
    }

    void aRecoveryCleansOnlyWhatNothingStandsOn()
    {
        Fixture f;
        QString error;
        auto setOf = [&](qint64 post, const QString &id) {
            return f.store->createArtifactSet({ id,
                                                post,
                                                f.queue->find(post)->runId,
                                                1,
                                                0,
                                                QStringLiteral("/r-%1").arg(id),
                                                QStringLiteral("/r-%1/a").arg(id),
                                                {} },
                                              &error);
        };
        // Queued, its preparation under way: what its entry stands on is C6.4's.
        const qint64 queued = f.add(QStringLiteral("queued"), true);
        const ArtifactSetRef current{ QStringLiteral("set-q"),
                                      1,
                                      0,
                                      0,
                                      QStringLiteral("/r-set-q") };
        QVERIFY(f.queue->engineBeginPreparation(queued, current));
        QVERIFY2(setOf(queued, current.id), qPrintable(error));
        // Failed while preparing, by a session gone since: nobody's.
        const qint64 left = f.add(QStringLiteral("left"), true);
        QVERIFY(f.queue->engineBeginPreparation(
            left,
            { QStringLiteral("set-l"), 1, 0, 0, QStringLiteral("/r-set-l") }));
        QVERIFY2(setOf(left, QStringLiteral("set-l")), qPrintable(error));
        QVERIFY(f.queue->engineFailPreparation(left, PrepStep::Compress, QStringLiteral("cut")));
        auto ownerOf = [&f](qint64 post) {
            return f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { post });
        };
        // Out of the queue, its set still to go: kept by this session, to be
        // cleaned now or at its next start (review 66d.5)...
        QCOMPARE(ownerOf(left).toString(), QStringLiteral("owner-A"));
        // ...nobody's as an earlier build left it.
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=NULL WHERE id=?"), { left });
        QCOMPARE(f.store->postsToRecover(&error).value_or(QList<qint64>{ -1 }),
                 QList<qint64>{ queued });
        QCOMPARE(
            f.store->cleanableSets(queued, &error).value_or(QStringList{ QStringLiteral("?") }),
            QStringList());
        bool released = true;
        QVERIFY(f.store->releaseIfRecovered(queued, &released, &error));
        QVERIFY(!released); // still queued
        QCOMPARE(ownerOf(queued).toString(), QStringLiteral("owner-A"));

        PostHistoryStore claimant(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        claimant.setOwnerId(QStringLiteral("owner-C"));
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-C"), &error), 1);
        QCOMPARE(claimant.postsToRecover(&error).value_or(QList<qint64>{ -1 }),
                 QList<qint64>{ left });
        // Another session's post: nothing of it to clean, nothing to let go.
        QCOMPARE(f.store->cleanableSets(left, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList());
        QVERIFY(f.store->releaseIfRecovered(left, &released, &error));
        QVERIFY(!released);
        QCOMPARE(ownerOf(left).toString(), QStringLiteral("owner-C"));
        // A tool that may still write keeps its set out of reach.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET tool_state='running' WHERE "
                                "artifact_set_id='set-l'"));
        QCOMPARE(claimant.cleanableSets(left, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList());
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET tool_state='stopped_verified' "
                                "WHERE artifact_set_id='set-l'"));
        QCOMPARE(claimant.cleanableSets(left, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList{ QStringLiteral("set-l") });
        // A source of the post still away: its staging folder is where it comes
        // back from, so nothing of the post is cleaned.
        f.scalar(QStringLiteral("INSERT INTO post_source_moves(post_id, run_id, artifact_set_id, "
                                "sequence, source_path, staged_path, native_identity_json, state) "
                                "SELECT post_id, created_by_run, artifact_set_id, 0, '/s', "
                                "'/r-set-l/a/s', '{}', 'moved' FROM post_artifact_sets WHERE "
                                "artifact_set_id='set-l'"));
        QCOMPARE(claimant.cleanableSets(left, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList());
        f.scalar(QStringLiteral("UPDATE post_source_moves SET state='restored'"));
        // What keepRar wanted unknown (an earlier build's set): kept, and said.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET retention_known=0 WHERE "
                                "artifact_set_id='set-l'"));
        QCOMPARE(claimant.cleanableSets(left, &error).value_or(QStringList{ QStringLiteral("?") }),
                 QStringList());
        QCOMPARE(claimant.setsOfUnknownRetention(left, &error).value_or(-1), 1);
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET retention_known=1 WHERE "
                                "artifact_set_id='set-l'"));
        QCOMPARE(claimant.setsOfUnknownRetention(left, &error).value_or(-1), 0);
        // Its set still there: not let go.
        QVERIFY(claimant.releaseIfRecovered(left, &released, &error));
        QVERIFY(!released);
        QVERIFY2(claimant.discardArtifactSet(left, QStringLiteral("set-l"), &error),
                 qPrintable(error));
        // Its places cannot be let go: nothing is, and nothing is said to be.
        f.scalar(QStringLiteral("INSERT INTO post_path_refs(post_id, role, path_key, scope, "
                                "access) VALUES(?, 'metadata', 'left-info', 'exact', 'write')"),
                 { left });
        f.scalar(QStringLiteral("CREATE TRIGGER refuse_release BEFORE UPDATE OF released_at ON "
                                "post_path_refs BEGIN SELECT RAISE(ABORT, 'injected'); END"));
        QVERIFY(!claimant.releaseIfRecovered(left, &released, &error));
        QVERIFY(!released);
        QCOMPARE(ownerOf(left).toString(), QStringLiteral("owner-C"));
        f.scalar(QStringLiteral("DROP TRIGGER refuse_release"));
        QVERIFY(claimant.releaseIfRecovered(left, &released, &error));
        QVERIFY(released);
        QVERIFY(ownerOf(left).isNull());
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_path_refs WHERE post_id=? "
                                         "AND released_at IS NULL"),
                          { left })
                     .toInt(),
                 0);
        QCOMPARE(claimant.postsToRecover(&error).value_or(QList<qint64>{ -1 }), QList<qint64>());
        // Kept by keepRar, or for a keepRar no one knows, a set a crash cut is no
        // leftover: nothing holds its post.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET state='preparing', retained=1 "
                                "WHERE artifact_set_id='set-l'"));
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-C"), &error), 0);
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET retained=0, retention_known=0 "
                                "WHERE artifact_set_id='set-l'"));
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-C"), &error), 0);
    }

    //! A transfer manifest begun for @p post: @p files files of @p parts articles
    //! of 16384 bytes, the first of each caught on its way; engaged when @p whole.
    static void beginManifest(Fixture &f, qint64 post, bool whole, int parts = 2, int files = 1)
    {
        for (int ordinal = 1; ordinal <= files; ++ordinal) {
            f.scalar(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                    "size_bytes, total_articles, status) VALUES(?, ?, ?, ?, ?, "
                                    "'posting')"),
                     { post,
                       ordinal,
                       QStringLiteral("/m/%1-%2.bin").arg(post).arg(ordinal),
                       16384 * (parts - 1) + 100,
                       parts });
            f.scalar(QStringLiteral("INSERT INTO post_articles(file_id, part, status, msg_id) "
                                    "SELECT id, 1, 'posting', ? FROM post_files WHERE post_id=? "
                                    "AND ordinal=?"),
                     { QStringLiteral("m%1-%2@x").arg(post).arg(ordinal), post, ordinal });
            f.scalar(QStringLiteral("INSERT INTO post_article_attempts(file_id, part, attempt_no, "
                                    "status, created_at) SELECT id, 1, 1, 'posting', "
                                    "'2026-11-29' FROM post_files WHERE post_id=? AND ordinal=?"),
                     { post, ordinal });
        }
        f.scalar(QStringLiteral(
                     "INSERT INTO post_info(post_id, article_size_bytes) VALUES(?, "
                     "16384) ON CONFLICT(post_id) DO UPDATE SET article_size_bytes=16384"),
                 { post });
        if (whole)
            f.scalar(QStringLiteral("UPDATE post_info SET transfer_manifest_complete=1, "
                                    "transfer_manifest_files=? WHERE post_id=?"),
                     { files, post });
    }

    void aRestorationIsWrittenOnlyWhileItsFactsHold()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("cut"), true);
        const QString first = f.queue->find(a)->runId;
        const ArtifactSetRef set{ QStringLiteral("set-c"), 1, 0, 0, QStringLiteral("/c") };
        QVERIFY(f.queue->engineBeginPreparation(a, set));
        QVERIFY2(f.store->createArtifactSet(
                     { set.id, a, first, 1, 0, set.root, QStringLiteral("/c/a"), {} },
                     &error),
                 qPrintable(error));
        // ngPost gone while it prepared: a cut attempt.
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QCOMPARE(facts->runState, QStringLiteral("preparing"));
        QCOMPARE(facts->setState, QStringLiteral("preparing"));
        const RestoreDecision decision = decideRestore(*f.queue->find(a), *facts, RestoreChecks{});
        QCOMPARE(decision.step, RestoreStep::Requeue);
        QVERIFY(decision.interruptRun);
        // Something changed since they were read: nothing is written.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET state='verified' WHERE "
                                "artifact_set_id='set-c'"));
        QVERIFY(!f.queue->engineRestore(a, decision, *facts));
        QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Preparing);
        QCOMPARE(f.queue->find(a)->runId, first);
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET state='preparing' WHERE "
                                "artifact_set_id='set-c'"));
        // They hold: the cut attempt ends once, for a technical cause; its set
        // goes as keepRar says, the post is prepared anew.
        QVERIFY(f.queue->engineRestore(a, decision, *facts));
        const QueueEntry *e = f.queue->find(a);
        // Its set kept by nobody is settled first: it never runs meanwhile.
        QCOMPARE(e->lifecycle, Lifecycle::Recovering);
        QVERIFY(!e->isEligible());
        QVERIFY(e->artifacts.isNull());
        QCOMPARE(e->runNo, 2);
        QCOMPARE(f.scalar(QStringLiteral("SELECT end_cause || '/' || state FROM post_runs WHERE "
                                         "run_id=?"),
                          { first })
                     .toString(),
                 QStringLiteral("technical/interrupted"));
        QCOMPARE(f.store->artifactSet(set.id)->state, QStringLiteral("invalidated"));
        // Taken up again: its successor is no cut attempt; settled, it is
        // queued, never interrupted again.
        HistoryQueueStore adapter(f.store.get());
        PostQueue again(&adapter, QStringLiteral("queue-A"));
        QVERIFY(again.load());
        const auto later = f.store->restoreFacts(a, &error);
        QVERIFY2(later, qPrintable(error));
        QCOMPARE(later->runState, QStringLiteral("queued"));
        const RestoreDecision settled = decideRestore(*again.find(a), *later, RestoreChecks{});
        QCOMPARE(settled.step, RestoreStep::Requeue);
        QVERIFY(!settled.interruptRun);
        QVERIFY(again.engineRestore(a, settled, *later));
        QCOMPARE(again.find(a)->lifecycle, Lifecycle::Queued);
        QCOMPARE(again.find(a)->runNo, 2);
    }

    void aBlockedRestorationKeepsWhatItsRunWentThrough()
    {
        Fixture f;
        QString error;
        const qint64 b = f.add(QStringLiteral("begun"));
        QVERIFY(f.queue->engineActivate(b));
        const QString run = f.queue->find(b)->runId;
        beginManifest(f, b, false);
        const auto facts = f.store->restoreFacts(b, &error);
        QVERIFY2(facts, qPrintable(error));
        const RestoreDecision decision = decideRestore(*f.queue->find(b), *facts, RestoreChecks{});
        QCOMPARE(decision.reason.code, QStringLiteral("manifest_incomplete"));
        QVERIFY(decision.interruptRun);
        QVERIFY(f.queue->engineRestore(b, decision, *facts));
        QCOMPARE(f.queue->find(b)->lifecycle, Lifecycle::Queued);
        // Its cut attempt ended once, there and then: nothing written later
        // (a hold, an edit) can make it look fresh.
        QCOMPARE(f.scalar(QStringLiteral("SELECT end_cause || '/' || state FROM post_runs WHERE "
                                         "run_id=?"),
                          { run })
                     .toString(),
                 QStringLiteral("technical/interrupted"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT blocked_reason FROM post_queue WHERE post_id=?"),
                          { b })
                     .toString(),
                 QStringLiteral("manifest_incomplete"));
        QVERIFY(f.queue->setHeld({ b }, true, f.queue->view()).ok());
        const auto later = f.store->restoreFacts(b, &error);
        QVERIFY2(later, qPrintable(error));
        const RestoreDecision again = decideRestore(*f.queue->find(b), *later, RestoreChecks{});
        QCOMPARE(again.reason.code, QStringLiteral("manifest_incomplete"));
        QVERIFY(!again.interruptRun);
    }

    void aWholeManifestPostedIsGivenItsResultOnceByItsRestoration()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("whole"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        beginManifest(f, a, true, 1);
        f.scalar(QStringLiteral("UPDATE post_articles SET status='posted' WHERE file_id IN "
                                "(SELECT id FROM post_files WHERE post_id=?)"),
                 { a });
        // Everything posted, ngPost gone before its result: written by its
        // restoration, from what the history proves, with no time added.
        auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(!facts->resultRecorded);
        const RestoreDecision decision = decideRestore(*f.queue->find(a), *facts, RestoreChecks{});
        QCOMPARE(decision.step, RestoreStep::Finalize);
        QVERIFY(f.queue->engineRestore(a, decision, *facts));
        QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Finalizing);
        QCOMPARE(f.queue->find(a)->runId, run);
        const QString ended = QStringLiteral(
            "SELECT result || '/' || end_cause || '/' || result_recorded || '/' || "
            "finalization_state || '/' || active_ms FROM post_runs WHERE run_id=?");
        QCOMPARE(f.scalar(ended, { run }).toString(),
                 QStringLiteral("success/normal/1/nzb_pending/0"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("success"));
        // Taken up again: the result it has is kept, never written twice.
        HistoryQueueStore adapter(f.store.get());
        PostQueue again(&adapter, QStringLiteral("queue-A"));
        QVERIFY(again.load());
        facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(facts->resultRecorded);
        const RestoreDecision same = decideRestore(*again.find(a), *facts, RestoreChecks{});
        QCOMPARE(same.step, RestoreStep::Finalize);
        QVERIFY(again.engineRestore(a, same, *facts));
        QCOMPARE(again.find(a)->runId, run);
        QCOMPARE(f.scalar(ended, { run }).toString(),
                 QStringLiteral("success/normal/1/nzb_pending/0"));
        // A post stopped by hand with articles left keeps its own result.
        const qint64 b = f.add(QStringLiteral("stopped"));
        QVERIFY(f.queue->engineActivate(b));
        const QString stopped = f.queue->find(b)->runId;
        beginManifest(f, b, true);
        AttemptResult manual;
        manual.postId = b;
        manual.runId = stopped;
        manual.result = QStringLiteral("cancelled");
        manual.endCause = QStringLiteral("user_stop");
        manual.activeMs = 4000;
        QVERIFY(f.queue->engineRecordResult(manual));
        facts = f.store->restoreFacts(b, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(facts->resultRecorded);
        QVERIFY(facts->filesRemaining > 0);
        const RestoreDecision kept = decideRestore(*f.queue->find(b), *facts, RestoreChecks{});
        QCOMPARE(kept.step, RestoreStep::Finalize);
        QVERIFY(f.queue->engineRestore(b, kept, *facts));
        QCOMPARE(f.scalar(ended, { stopped }).toString(),
                 QStringLiteral("cancelled/user_stop/1/nzb_pending/4000"));
    }

    void aPostedArticleWithoutItsMessageIdIsNeverTakenForSent()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("unusable"));
        QVERIFY(f.queue->engineActivate(a));
        const QString run = f.queue->find(a)->runId;
        beginManifest(f, a, true, 1);
        f.scalar(QStringLiteral("UPDATE post_articles SET status='posted', msg_id=NULL WHERE "
                                "file_id IN (SELECT id FROM post_files WHERE post_id=?)"),
                 { a });
        // Posted, but no NZB can name it: never a success written for it (lot C6.5).
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(!facts->manifestConsistent);
        const RestoreDecision decision = decideRestore(*f.queue->find(a), *facts, RestoreChecks{});
        QCOMPARE(decision.reason.code, QStringLiteral("manifest_incomplete"));
        QVERIFY(f.queue->engineRestore(a, decision, *facts));
        // Its cut attempt ends for a technical cause, the post blocked.
        QCOMPARE(f.scalar(QStringLiteral("SELECT end_cause || '/' || state FROM post_runs WHERE "
                                         "run_id=?"),
                          { run })
                     .toString(),
                 QStringLiteral("technical/interrupted"));
        QVERIFY(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString()
                != QLatin1String("success"));
        QCOMPARE(f.queue->find(a)->blocked.code, QStringLiteral("manifest_incomplete"));
    }

    void aDeliverableIsNeverRebuiltFromWhatNoNzbCanName()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("named"));
        QVERIFY(f.queue->engineActivate(a));
        auto facts = f.store->deliverableFacts(a, f.queue->find(a)->runId, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(!facts->engaged);
        QVERIFY(!facts->posted);
        beginManifest(f, a, true, 1, 2);
        f.scalar(QStringLiteral("UPDATE post_articles SET status='posted' WHERE file_id IN "
                                "(SELECT id FROM post_files WHERE post_id=?)"),
                 { a });
        facts = f.store->deliverableFacts(a, f.queue->find(a)->runId, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(facts->engaged && facts->intact && facts->posted);
        // A posted article its NZB could not name: never whole (lot C6.5),
        // whatever the result of its run; one still to send is no gap.
        f.scalar(QStringLiteral("UPDATE post_articles SET msg_id=NULL WHERE file_id IN (SELECT id "
                                "FROM post_files WHERE post_id=? AND ordinal=2)"),
                 { a });
        facts = f.store->deliverableFacts(a, f.queue->find(a)->runId, &error);
        QVERIFY(!facts->intact);
        QVERIFY(facts->posted);
        f.scalar(QStringLiteral("UPDATE post_articles SET status='pending' WHERE file_id IN "
                                "(SELECT id FROM post_files WHERE post_id=? AND ordinal=2)"),
                 { a });
        facts = f.store->deliverableFacts(a, f.queue->find(a)->runId, &error);
        QVERIFY(facts->intact);
        QVERIFY(facts->posted);
    }

    void aManifestShortOfAFileOrChangedSinceIsNeverTakenForWhole()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("short"));
        QVERIFY(f.queue->engineActivate(a));
        beginManifest(f, a, true, 1, 2);
        f.scalar(QStringLiteral("UPDATE post_articles SET status='posted' WHERE file_id IN "
                                "(SELECT id FROM post_files WHERE post_id=?)"),
                 { a });
        auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(facts->manifestConsistent);
        QCOMPARE(facts->articleSize, qint64(16384));
        QCOMPARE(facts->filesRemaining, 0);
        auto decide = [&f, a](const RestoreFacts &now) {
            return decideRestore(*f.queue->find(a), now, RestoreChecks{});
        };
        QCOMPARE(decide(*facts).step, RestoreStep::Finalize);
        // A file numbered past a gap: no whole manifest.
        f.scalar(QStringLiteral("UPDATE post_files SET ordinal=3 WHERE post_id=? AND ordinal=2"),
                 { a });
        QVERIFY(!f.store->restoreFacts(a, &error)->manifestConsistent);
        f.scalar(QStringLiteral("UPDATE post_files SET ordinal=2 WHERE post_id=? AND ordinal=3"),
                 { a });
        // Its geometry changed after the decision, before it is written:
        // nothing is.
        facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        const RestoreDecision decision = decide(*facts);
        f.scalar(QStringLiteral("UPDATE post_info SET article_size_bytes=1 WHERE post_id=?"),
                 { a });
        QCOMPARE(f.store->restoreFacts(a, &error)->articleSize, qint64(-1));
        QVERIFY(!f.queue->engineRestore(a, decision, *facts));
        QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Posting);
        f.scalar(QStringLiteral("UPDATE post_info SET article_size_bytes=16384 WHERE post_id=?"),
                 { a });
        // Its last file gone: what is left is not the manifest it engaged.
        f.scalar(QStringLiteral("DELETE FROM post_articles WHERE file_id IN (SELECT id FROM "
                                "post_files WHERE post_id=? AND ordinal=2)"),
                 { a });
        f.scalar(QStringLiteral("DELETE FROM post_article_attempts WHERE file_id IN (SELECT id "
                                "FROM post_files WHERE post_id=? AND ordinal=2)"),
                 { a });
        f.scalar(QStringLiteral("DELETE FROM post_files WHERE post_id=? AND ordinal=2"), { a });
        facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(!facts->manifestConsistent);
        QCOMPARE(decide(*facts).reason.code, QStringLiteral("manifest_incomplete"));
        // Blocked so, and written again: its engaged count is never taken
        // from the rows left, nor made up when it was never known.
        f.scalar(QStringLiteral("UPDATE post_info SET transfer_manifest_files=NULL WHERE "
                                "post_id=?"),
                 { a });
        HistoryQueueStore adapter(f.store.get());
        PostQueue reopened(&adapter, QStringLiteral("queue-A"));
        QVERIFY(reopened.load());
        QVERIFY(reopened.find(a)->transferManifestEngaged);
        facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(reopened.engineRestore(a, decideRestore(*reopened.find(a), *facts, {}), *facts));
        QVERIFY(f.scalar(QStringLiteral("SELECT transfer_manifest_files FROM post_info WHERE "
                                        "post_id=?"),
                         { a })
                    .isNull());
        QVERIFY(!f.store->restoreFacts(a, &error)->manifestConsistent);
        // Engaged again by a resume starting: never counted from the rows left,
        // the count its post ended with first.
        f.scalar(QStringLiteral("UPDATE posts SET nb_files=2 WHERE id=?"), { a });
        QVERIFY2(f.store->markTransferManifestComplete(a, &error), qPrintable(error));
        QCOMPARE(f.scalar(QStringLiteral("SELECT transfer_manifest_files FROM post_info WHERE "
                                         "post_id=?"),
                          { a })
                     .toInt(),
                 2);
        f.scalar(QStringLiteral("UPDATE posts SET nb_files=0 WHERE id=?"), { a });
        QVERIFY2(f.store->markTransferManifestComplete(a, &error), qPrintable(error));
        QCOMPARE(f.scalar(QStringLiteral("SELECT transfer_manifest_files FROM post_info WHERE "
                                         "post_id=?"),
                          { a })
                     .toInt(),
                 2);
        QVERIFY(!f.store->restoreFacts(a, &error)->manifestConsistent);
        // Engaged already, its count unknown: never counted from what is left.
        f.scalar(QStringLiteral("UPDATE post_info SET transfer_manifest_files=NULL WHERE "
                                "post_id=?"),
                 { a });
        QVERIFY2(f.store->markTransferManifestComplete(a, &error), qPrintable(error));
        QVERIFY(f.scalar(QStringLiteral("SELECT transfer_manifest_files FROM post_info WHERE "
                                        "post_id=?"),
                         { a })
                    .isNull());
        // A resume from the history: refused once its count says it is short,
        // left to the rows when nothing can tell.
        QCOMPARE(f.store->manifestIntact(a, &error).value_or(false), true);
        f.scalar(QStringLiteral("UPDATE posts SET nb_files=2 WHERE id=?"), { a });
        QCOMPARE(f.store->manifestIntact(a, &error).value_or(true), false);
    }

    void aHugeManifestIsReadWithoutOverflow()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("huge"));
        QVERIFY(f.queue->engineActivate(a));
        beginManifest(f, a, true, 2);
        // Parts far into a file of several TiB: their places add up past 2^63.
        f.scalar(QStringLiteral("UPDATE post_articles SET pos=6000000000000000000 WHERE file_id IN "
                                "(SELECT id FROM post_files WHERE post_id=?)"),
                 { a });
        f.scalar(QStringLiteral("INSERT INTO post_articles(file_id, part, pos, status) SELECT id, "
                                "2, 7000000000000000000, 'posting' FROM post_files WHERE "
                                "post_id=?"),
                 { a });
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QVERIFY(!facts->manifestPrint.isEmpty());
    }

    void aResumeIsWrittenOnlyForTheFilesItWasDecidedOn()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("files"));
        QVERIFY(f.queue->engineActivate(a));
        beginManifest(f, a, true, 1, 2);
        f.scalar(QStringLiteral("UPDATE post_articles SET status='posted' WHERE file_id=(SELECT "
                                "id FROM post_files WHERE post_id=? AND ordinal=1)"),
                 { a });
        f.scalar(QStringLiteral("UPDATE post_articles SET status='unknown' WHERE file_id=(SELECT "
                                "id FROM post_files WHERE post_id=? AND ordinal=2)"),
                 { a });
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QCOMPARE(facts->filesRemaining, 1);
        QVERIFY(facts->neededFiles.startsWith(QStringLiteral("2|")));
        const RestoreDecision decision = decideRestore(*f.queue->find(a), *facts, RestoreChecks{});
        QCOMPARE(decision.step, RestoreStep::Resume);
        // Its statuses swapped since: another file to check on disk, nothing
        // written.
        f.scalar(QStringLiteral("UPDATE post_articles SET status=CASE status WHEN 'posted' THEN "
                                "'unknown' ELSE 'posted' END WHERE file_id IN (SELECT id FROM "
                                "post_files WHERE post_id=?)"),
                 { a });
        QVERIFY(f.store->restoreFacts(a, &error)->neededFiles.startsWith(QStringLiteral("1|")));
        QVERIFY(!f.queue->engineRestore(a, decision, *facts));
        QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Posting);
    }

    void aPasswordNotKeptIsNeverReadBackForAnotherRecipe()
    {
        Fixture f; // keeps passwords at the admission
        QString error;
        const qint64 a = f.add(QStringLiteral("changed"), true);
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT rar_pass FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("secret-changed"));
        // Then no longer: a password entered again is not written, and the
        // older one is no longer said to be its own.
        PostHistoryStore unkept(f.dir.filePath(QStringLiteral("history.sqlite")), false);
        unkept.setOwnerId(QStringLiteral("owner-A"));
        HistoryQueueStore adapter(&unkept);
        PostQueue queue(&adapter, QStringLiteral("queue-A"));
        QVERIFY(queue.load());
        QCOMPARE(queue.find(a)->options.job.rarPass, QStringLiteral("secret-changed"));
        PersistedQueueOptions entered = queue.find(a)->options;
        entered.job.rarPass = QStringLiteral("entered-again");
        QVERIFY(queue.edit(a, entered, queue.view()).ok());
        QCOMPARE(f.scalar(QStringLiteral("SELECT rar_pass || '/' || password_stored FROM posts "
                                         "WHERE id=?"),
                          { a })
                     .toString(),
                 QStringLiteral("secret-changed/0"));
        PostQueue reopened(&adapter, QStringLiteral("queue-A"));
        QVERIFY(reopened.load());
        QVERIFY(reopened.find(a)->options.job.rarPass.isEmpty());
        // Nor by a resume: it reads the secret its own NZB files hold.
        PostHistoryStore::PostDetails details;
        QVERIFY2(unkept.loadPostDetails(a, &details, &error), qPrintable(error));
        QVERIFY(details.rarPass.isEmpty());
        QVERIFY(details.post.hasPassword);
        // Nor by its post info sheet.
        PostHistoryStore::PostInfoRecord record;
        QVERIFY2(unkept.loadPostInfoRecord(a, &record, &error), qPrintable(error));
        QVERIFY(record.rarPass.isEmpty());
    }

    void thePasswordFlagsFollowTheRecipe()
    {
        Fixture f;
        QString error;
        const qint64 a = f.queue
                             ->submit(makeOptions(QStringLiteral("flags"), true), Origin::Quick, 0)
                             .postIds.value(0);
        auto flags = [&f, a] {
            return f
                .scalar(QStringLiteral("SELECT COALESCE(rar_pass, '-') || '/' || has_password || "
                                       "'/' || password_stored FROM posts WHERE id=?"),
                        { a })
                .toString();
        };
        QCOMPARE(flags(), QStringLiteral("-/0/0"));
        // A password given while the history keeps none: one is said to be
        // there, none kept, and a resume looks for it in its own files.
        PostHistoryStore unkept(f.dir.filePath(QStringLiteral("history.sqlite")), false);
        unkept.setOwnerId(QStringLiteral("owner-A"));
        HistoryQueueStore adapter(&unkept);
        PostQueue queue(&adapter, QStringLiteral("queue-A"));
        QVERIFY(queue.load());
        PersistedQueueOptions given = queue.find(a)->options;
        given.passwordOrigin = PasswordOrigin::Provided;
        given.job.rarPass = QStringLiteral("given");
        QVERIFY(queue.edit(a, given, queue.view()).ok());
        QCOMPARE(flags(), QStringLiteral("-/1/0"));
        // Kept, then taken away: none is said again, the old one never read.
        QVERIFY(f.queue->load());
        given = f.queue->find(a)->options;
        given.job.rarPass = QStringLiteral("kept");
        QVERIFY(f.queue->edit(a, given, f.queue->view()).ok());
        QCOMPARE(flags(), QStringLiteral("kept/1/1"));
        given = f.queue->find(a)->options;
        given.passwordOrigin = PasswordOrigin::Absent;
        given.job.rarPass.clear();
        QVERIFY(f.queue->edit(a, given, f.queue->view()).ok());
        QCOMPARE(flags(), QStringLiteral("kept/0/0"));
        PostHistoryStore::PostDetails details;
        QVERIFY2(f.store->loadPostDetails(a, &details, &error), qPrintable(error));
        QVERIFY(details.rarPass.isEmpty());
        // Given again, then purged from the history: a hold writes none back.
        given = f.queue->find(a)->options;
        given.passwordOrigin = PasswordOrigin::Provided;
        given.job.rarPass = QStringLiteral("purged");
        QVERIFY(f.queue->edit(a, given, f.queue->view()).ok());
        QCOMPARE(flags(), QStringLiteral("purged/1/1"));
        QVERIFY2(f.store->purgePassword(a, &error), qPrintable(error));
        QVERIFY(f.queue->setHeld({ a }, true, f.queue->view()).ok());
        QCOMPARE(flags(), QStringLiteral("/1/0"));
    }

    void aPasswordDrawnAgainIsTheHistorysOrNothingIsLetGo()
    {
        Fixture f; // keeps passwords
        QString error;
        PersistedQueueOptions o = makeOptions(QStringLiteral("drawn"), true);
        o.passwordOrigin = PasswordOrigin::Generated;
        o.job.rarPass = QStringLiteral("lost-secret");
        const qint64 a = f.queue->submit(o, Origin::Quick, 3).postIds.value(0);
        const QString run = f.queue->find(a)->runId;
        const ArtifactSetRef ref{ QStringLiteral("set-d"), 1, 0, 0, QStringLiteral("/d") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        QVERIFY2(f.store->createArtifactSet(
                     { ref.id, a, run, 1, 0, ref.root, QStringLiteral("/d/a"), {} },
                     &error),
                 qPrintable(error));
        // Its secret is lost, as when the history keeps none.
        f.scalar(QStringLiteral("UPDATE posts SET rar_pass=NULL WHERE id=?"), { a });
        HistoryQueueStore adapter(f.store.get());
        PostQueue reopened(&adapter, QStringLiteral("queue-A"));
        QVERIFY(reopened.load());
        QVERIFY(reopened.find(a)->options.job.rarPass.isEmpty());
        RestoreChecks checks;
        checks.secret = RestoreChecks::Secret::Missing;
        auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        RestoreDecision decision = decideRestore(*reopened.find(a), *facts, checks);
        QVERIFY(decision.reroll);
        // Nothing to draw it with: blocked, its set kept, its attempt ended once.
        RestoreDecision applied;
        QVERIFY(reopened.engineRestore(a, decision, *facts, &applied));
        QCOMPARE(applied.step, RestoreStep::Block);
        QCOMPARE(reopened.find(a)->blocked.code, QStringLiteral("password_required"));
        QCOMPARE(reopened.find(a)->artifacts.id, ref.id);
        // Drawn: written with the rest, its old set let go.
        reopened.setRerollFunction([](PersistedQueueOptions &options) {
            options.job.rarPass = QStringLiteral("drawn-again");
        });
        facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        decision = decideRestore(*reopened.find(a), *facts, checks);
        QVERIFY(reopened.engineRestore(a, decision, *facts, &applied));
        QCOMPARE(applied.step, RestoreStep::Requeue);
        QVERIFY(reopened.find(a)->artifacts.isNull());
        QVERIFY(!reopened.find(a)->blocked.isBlocked());
        QCOMPARE(f.scalar(QStringLiteral("SELECT rar_pass || '/' || password_stored || '/' || "
                                         "password_origin FROM posts WHERE id=?"),
                          { a })
                     .toString(),
                 QStringLiteral("drawn-again/1/generated"));
        QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("invalidated"));
    }

    void anEditAfterARestorationsBlockLetsItsSetGo()
    {
        Fixture f;
        QString error;
        PersistedQueueOptions o = makeOptions(QStringLiteral("confirm"), true);
        o.passwordOrigin = PasswordOrigin::Fixed;
        const qint64 a = f.queue->submit(o, Origin::Quick, 3).postIds.value(0);
        const ArtifactSetRef ref{ QStringLiteral("set-e"), 1, 0, 0, QStringLiteral("/e") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        // Blocked by its restoration, its set still attached.
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        const RestoreDecision block{ RestoreStep::Block,
                                     { QStringLiteral("password_confirm"), {} },
                                     false,
                                     false };
        QVERIFY(f.queue->engineRestore(a, block, *facts));
        QCOMPARE(f.queue->find(a)->lifecycle, Lifecycle::Queued);
        QCOMPARE(f.queue->find(a)->artifacts.id, ref.id);
        // A password entered again: the set made with the lost one goes.
        PersistedQueueOptions entered = f.queue->find(a)->options;
        entered.job.rarPass = QStringLiteral("entered");
        QVERIFY(f.queue->edit(a, entered, f.queue->view()).ok());
        QVERIFY(f.queue->find(a)->artifacts.isNull());
        // Kept as the history keeps passwords, with the edit.
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT rar_pass FROM posts WHERE id=?"), { a }).toString(),
            QStringLiteral("entered"));
    }

    void aResumedPostForgetsOnlyItsOwnArticlesOnTheirWay()
    {
        Fixture f;
        QString error;
        const qint64 c = f.add(QStringLiteral("resumed"));
        const qint64 d = f.add(QStringLiteral("other"));
        QVERIFY(f.queue->engineActivate(c));
        const QString run = f.queue->find(c)->runId;
        beginManifest(f, c, true);
        beginManifest(f, d, true);
        const auto facts = f.store->restoreFacts(c, &error);
        QVERIFY2(facts, qPrintable(error));
        QCOMPARE(facts->filesRemaining, 1);
        const RestoreDecision decision = decideRestore(*f.queue->find(c), *facts, RestoreChecks{});
        QCOMPARE(decision.step, RestoreStep::Resume);
        // A write refused half way: nothing of it is kept.
        f.scalar(QStringLiteral("CREATE TRIGGER refuse_attempts BEFORE UPDATE ON "
                                "post_article_attempts BEGIN SELECT RAISE(ABORT, 'injected'); "
                                "END"));
        QVERIFY(!f.queue->engineRestore(c, decision, *facts));
        QCOMPARE(f.queue->find(c)->runId, run);
        QCOMPARE(f.scalar(QStringLiteral("SELECT a.status FROM post_articles a JOIN post_files pf "
                                         "ON pf.id=a.file_id WHERE pf.post_id=?"),
                          { c })
                     .toString(),
                 QStringLiteral("posting"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT run_id FROM post_queue WHERE post_id=?"), { c })
                     .toString(),
                 run);
        f.scalar(QStringLiteral("DROP TRIGGER refuse_attempts"));
        QVERIFY(f.queue->engineRestore(c, decision, *facts));
        QVERIFY(f.queue->find(c)->transferManifestEngaged);
        QVERIFY(f.queue->find(c)->runId != run);
        auto statusOf = [&f](qint64 post, const QString &table) {
            return f
                .scalar(QStringLiteral("SELECT t.status FROM %1 t JOIN post_files pf ON "
                                       "pf.id=t.file_id WHERE pf.post_id=?")
                            .arg(table),
                        { post })
                .toString();
        };
        QCOMPARE(statusOf(c, QStringLiteral("post_articles")), QStringLiteral("unknown"));
        QCOMPARE(statusOf(c, QStringLiteral("post_article_attempts")), QStringLiteral("unknown"));
        QCOMPARE(statusOf(d, QStringLiteral("post_articles")), QStringLiteral("posting"));
        QCOMPARE(statusOf(d, QStringLiteral("post_article_attempts")), QStringLiteral("posting"));
        // Its Message-ID stays.
        QCOMPARE(f.scalar(QStringLiteral("SELECT a.msg_id FROM post_articles a JOIN post_files pf "
                                         "ON pf.id=a.file_id WHERE pf.post_id=?"),
                          { c })
                     .toString(),
                 QStringLiteral("m%1-1@x").arg(c));
    }

    void aFinishedPostLeavesWithItsResultAndItsOwner()
    {
        Fixture f;
        QString error;
        const qint64 e = f.add(QStringLiteral("finished"));
        QVERIFY(f.queue->engineActivate(e));
        const QString run = f.queue->find(e)->runId;
        // F3 written, ngPost gone before the entry was taken out.
        f.scalar(QStringLiteral("UPDATE post_runs SET state='terminal', result='success', "
                                "result_recorded=1, finalization_state='complete' WHERE run_id=?"),
                 { run });
        const auto facts = f.store->restoreFacts(e, &error);
        QVERIFY2(facts, qPrintable(error));
        const RestoreDecision decision = decideRestore(*f.queue->find(e), *facts, RestoreChecks{});
        QCOMPARE(decision.step, RestoreStep::Retire);
        QVERIFY(f.queue->engineRestore(e, decision, *facts));
        QVERIFY(!f.queue->find(e));
        QVERIFY(!f.queue->order().contains(e));
        QCOMPARE(f.scalar(QStringLiteral("SELECT result FROM post_runs WHERE run_id=?"), { run })
                     .toString(),
                 QStringLiteral("success"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { e }).toString(),
            QStringLiteral("owner-A"));
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue WHERE post_id=?"), { e })
                     .toInt(),
                 0);
    }

    void aPreparedSetHeldSinceIsPreparedAgain()
    {
        Fixture f;
        QString error;
        PersistedQueueOptions o = makeOptions(QStringLiteral("held"), true);
        const qint64 a = f.queue->submit(o, Origin::Quick, 3).postIds.value(0);
        const QString run = f.queue->find(a)->runId;
        const ArtifactSetRef ref{ QStringLiteral("set-h"), 1, 0, 0, QStringLiteral("/h") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        QVERIFY2(f.store->createArtifactSet(
                     { ref.id, a, run, 1, 0, ref.root, QStringLiteral("/h/archives"), {} },
                     &error),
                 qPrintable(error));
        QVERIFY(f.queue->engineRecordPrepared(a, ref));
        QVERIFY2(f.store->recordPreparedArtifacts(a,
                                                  run,
                                                  ref.id,
                                                  { { 0,
                                                      QStringLiteral("/h/archives/held.rar"),
                                                      1000,
                                                      QStringLiteral("2026-11-29T10:00:00Z"),
                                                      QStringLiteral("{\"dev\":1,\"ino\":11}"),
                                                      QStringLiteral("archive"),
                                                      true,
                                                      QStringLiteral("alt.binaries.test") } },
                                                  &error),
                 qPrintable(error));
        // Held after its preparation: its revision moved on, not its set.
        QVERIFY(f.queue->setHeld({ a }, true, f.queue->view()).ok());
        const quint64 revision = f.queue->find(a)->recipeRevision;
        QVERIFY(revision > 0);
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        QCOMPARE(facts->setState, QStringLiteral("verified"));
        RestoreChecks checks;
        checks.setIntact = true; // as the disk would say
        const RestoreDecision decision = decideRestore(*f.queue->find(a), *facts, checks);
        QCOMPARE(decision.step, RestoreStep::Prepared);
        QVERIFY(f.queue->engineRestore(a, decision, *facts));
        const QueueEntry *e = f.queue->find(a);
        QCOMPARE(e->lifecycle, Lifecycle::Prepared);
        QCOMPARE(e->artifacts.id, ref.id);
        QVERIFY(e->held);
        QCOMPARE(e->runId, run);
        QCOMPARE(e->tabNumber, 3);
        QCOMPARE(e->recipeRevision, revision);
    }

    void anotherSessionsPostIsNeverRestoredHere()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("theirs"));
        QVERIFY(f.queue->engineActivate(a));
        const auto facts = f.store->restoreFacts(a, &error);
        QVERIFY2(facts, qPrintable(error));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-B' WHERE id=?"), { a });
        error.clear();
        QVERIFY(!f.store->restoreFacts(a, &error));
        QVERIFY2(error.startsWith(QStringLiteral("not_owner")), qPrintable(error));
        const RestoreDecision decision = decideRestore(*f.queue->find(a), *facts, RestoreChecks{});
        QVERIFY(!f.queue->engineRestore(a, decision, *facts));
        QCOMPARE(f.scalar(QStringLiteral("SELECT state FROM post_runs WHERE run_id=?"),
                          { f.queue->find(a)->runId })
                     .toString(),
                 QStringLiteral("posting"));
    }

    void aScanThatBreaksOffIsNoShorterList()
    {
        Fixture f;
        QString error;
        const qint64 a = f.add(QStringLiteral("broken"), true);
        const QString run = f.queue->find(a)->runId;
        for (int generation : { 1, 2 })
            QVERIFY2(f.store->createArtifactSet({ QStringLiteral("set-%1").arg(generation),
                                                  a,
                                                  run,
                                                  generation,
                                                  0,
                                                  QStringLiteral("/b%1").arg(generation),
                                                  QStringLiteral("/b%1/a").arg(generation),
                                                  {} },
                                                &error),
                     qPrintable(error));
        QCOMPARE(f.store->artifactSetIds(a, &error).size(), 2);
        // The second row cannot be computed: the read breaks off after the first.
        f.scalar(QStringLiteral("ALTER TABLE post_artifact_sets RENAME TO real_sets"));
        f.scalar(QStringLiteral("CREATE VIEW post_artifact_sets AS SELECT CASE WHEN generation=2 "
                                "THEN abs(-9223372036854775808) ELSE artifact_set_id END AS "
                                "artifact_set_id, post_id, state, generation FROM real_sets"));
        error.clear();
        QVERIFY(f.store->artifactSetIds(a, &error).isEmpty());
        QVERIFY(!error.isEmpty());
    }

    void aPostedSetACrashLeftBehindIsStillToRecover_data()
    {
        QTest::addColumn<bool>("keepRar");
        QTest::addColumn<QString>("result");
        QTest::addColumn<QString>("resumed"); //!< the result of a resume, if any
        QTest::addColumn<bool>("toRecover");
        const QString none;
        const QString success = QStringLiteral("success");
        const QString partial = QStringLiteral("partial");
        QTest::newRow("archives to delete") << false << success << none << true;
        QTest::newRow("archives keepRar keeps") << true << success << none << false;
        // Some articles still to post: a resume needs these archives...
        QTest::newRow("archives a resume needs") << false << partial << none << false;
        // ...even once a resume, partial too, has let their set go.
        QTest::newRow("archives a resume still posts") << false << partial << partial << false;
        // Let go of by a resume, a set keeps what keepRar decided for it.
        QTest::newRow("archives kept through a resume") << true << partial << success << false;
        QTest::newRow("archives deleted after a resume") << false << partial << success << true;
    }

    void aPostedSetACrashLeftBehindIsStillToRecover()
    {
        QFETCH(bool, keepRar);
        QFETCH(QString, result);
        QFETCH(QString, resumed);
        QFETCH(bool, toRecover);
        Fixture f;
        PersistedQueueOptions o = makeOptions(QStringLiteral("posted"), true);
        o.job.keepRar = keepRar;
        const qint64 a = f.queue->submit(o, Origin::Quick, 3).postIds.value(0);
        const QString run = f.queue->find(a)->runId;
        const ArtifactSetRef ref{ QStringLiteral("set-p"), 1, 0, 0, QStringLiteral("/tmp/root") };
        QVERIFY(f.queue->engineBeginPreparation(a, ref));
        QString error;
        QVERIFY2(f.store->createArtifactSet(
                     { ref.id, a, run, 1, 0, ref.root, QStringLiteral("/tmp/root/archives"), {} },
                     &error),
                 qPrintable(error));
        QVERIFY(f.queue->engineRecordPrepared(a, ref));
        QVERIFY2(f.store->recordPreparedArtifacts(a,
                                                  run,
                                                  ref.id,
                                                  { { 0,
                                                      QStringLiteral(
                                                          "/tmp/root/archives/posted.rar"),
                                                      1000,
                                                      QStringLiteral("2026-11-23T10:00:00Z"),
                                                      QStringLiteral("{\"dev\":1,\"ino\":10}"),
                                                      QStringLiteral("archive"),
                                                      true,
                                                      QStringLiteral("alt.binaries.test") } },
                                                  &error),
                 qPrintable(error));
        QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("verified"));
        // Posted, F3 written, then ngPost gone before its archives were cleaned.
        QVERIFY(f.queue->engineActivate(a));
        // Its transfer manifest: what a resume would post again.
        f.scalar(QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, status) "
                                "VALUES(?, 0, '/tmp/root/archives/posted.rar', 'posting')"),
                 { a });
        QVERIFY(f.queue->engineRecordResult(attempt(a, run, result)));
        QVERIFY(f.queue->engineFinishFinalization(a, run, FinalizationStep::Kind::Complete));
        QCOMPARE(f.store->artifactSet(ref.id)->retained, keepRar);
        if (!resumed.isEmpty()) {
            // Resumed from the history: the set let go of, its files posted.
            QVERIFY(f.queue->enqueueExisting(a, o, Origin::Quick).ok());
            QCOMPARE(f.store->artifactSet(ref.id)->state, QStringLiteral("invalidated"));
            QCOMPARE(f.store->artifactSet(ref.id)->retained, keepRar);
            const QString again = f.queue->find(a)->runId;
            QVERIFY(f.queue->engineActivate(a));
            QVERIFY(f.queue->engineRecordResult(attempt(a, again, resumed)));
            QVERIFY(f.queue->engineFinishFinalization(a, again, FinalizationStep::Kind::Complete));
        }
        PostHistoryStore claimant(f.dir.filePath(QStringLiteral("history.sqlite")), true);
        claimant.setOwnerId(QStringLiteral("owner-C"));
        QCOMPARE(claimant.claimOrphanPosts(QStringLiteral("owner-A"),
                                           QStringLiteral("owner-C"),
                                           &error),
                 toRecover ? 1 : 0);
        const QVariant owner = f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"),
                                        { a });
        if (toRecover)
            QCOMPARE(owner.toString(), QStringLiteral("owner-C"));
        else
            QVERIFY(owner.isNull()); // kept on purpose, or for its resume: nothing to recover
        // Written by an earlier build, whose keepRar choice is unknown: its
        // archives stay, never taken for leftovers.
        f.scalar(QStringLiteral("UPDATE post_artifact_sets SET retained=0, retention_known=0"));
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=NULL"));
        QCOMPARE(claimant.claimOwnerlessPosts(QStringLiteral("owner-C"), &error), 0);
        // Never claimed for that, but said, by the discovery too.
        QCOMPARE(claimant.unknownRetentionSets(&error).value_or(-1), 1);
        const orphanclaims::Result found = orphanclaims::claim(claimant,
                                                               claimant.databaseFile(),
                                                               QStringLiteral("queue-C"),
                                                               Domain::Session);
        QVERIFY2(found.error.isEmpty(), qPrintable(found.error));
        QCOMPARE(found.journals, 0);
        QCOMPARE(found.retentionUnknown, 1);
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='owner-B'"));
        QCOMPARE(claimant.unknownRetentionSets(&error).value_or(-1), 0); // someone else's
    }

    //! The file a store at @p path opens, as SQLite named it; empty if refused.
    static QString openedFile(const QString &path, QString *error)
    {
        PostHistoryStore store(path, true);
        if (!store.initialize(error))
            return {};
        // What a queue would hold its locks by: the very file named.
        return store.databaseFile() == store.dbPath() ? store.dbPath() : QStringLiteral("<none>");
    }

    void aFailedOpeningNeverLeavesTheNextOneOnTheOldFile()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        const QString first = dir.filePath(QStringLiteral("first.sqlite"));
        const QString second = dir.filePath(QStringLiteral("second.sqlite"));
        QString error;
        QVERIFY2(!openedFile(first, &error).isEmpty(), qPrintable(error));
        const QString alias = dir.filePath(QStringLiteral("alias.sqlite"));
        QVERIFY(QFile::link(first, alias));
        // Opened by the alias while another program holds the first database.
        const QString name = QStringLiteral("holder");
        {
            QSqlDatabase holder = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            holder.setDatabaseName(first);
            QVERIFY(holder.open());
            QSqlQuery q(holder);
            QVERIFY(q.exec(QStringLiteral("BEGIN IMMEDIATE")));
            PostHistoryStore::setBusyTimeoutForTest(50);
            const auto reset = qScopeGuard([] { PostHistoryStore::resetBusyTimeoutForTest(); });
            PostHistoryStore store(alias, true);
            QVERIFY(!store.initialize(&error));
            // The alias now leads elsewhere: the next attempt opens that file.
            QVERIFY(QFile::remove(alias));
            QVERIFY(QFile::link(second, alias));
            QVERIFY(q.exec(QStringLiteral("COMMIT")));
            QVERIFY2(store.initialize(&error), qPrintable(error));
            QCOMPARE(store.dbPath(),
                     QFileInfo(dir.path()).canonicalFilePath() + QStringLiteral("/second.sqlite"));
            QString claimed;
            QCOMPARE(store.claimQueue(QStringLiteral("q"),
                                      QStringLiteral("o"),
                                      QStringLiteral("q2"),
                                      QStringLiteral("o2"),
                                      Domain::Session,
                                      &claimed),
                     -1); // any call: it reads the second database, schema and all
        }
        QSqlDatabase::removeDatabase(name);
        QVERIFY(QFileInfo(second).size() > 0); // its schema was written there
#endif
    }

    void aClaimNeverProbesUnderAnotherNameThanItsHistory()
    {
#ifdef Q_OS_WIN
        QSKIP("symbolic links need a privilege the test runners do not have");
#else
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("history.sqlite"));
        const QString alias = dir.filePath(QStringLiteral("alias.sqlite"));
        QVERIFY(QFile::link(db, alias));
        PostHistoryStore fresh(alias, true);
        fresh.setOwnerId(QStringLiteral("owner-C"));
        // Given the alias it was configured with: opened first, then refused.
        const orphanclaims::Result claimed = orphanclaims::claim(fresh,
                                                                 alias,
                                                                 QStringLiteral("queue-C"),
                                                                 Domain::Session);
        QVERIFY2(claimed.error.startsWith(QStringLiteral("lock_space_mismatch")),
                 qPrintable(claimed.error));
#endif
    }

    void aHistoryIsOpenedAndLockedByTheFileSqliteOpens()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("history.sqlite"));
        QString error;
        const QString file = openedFile(db, &error);
        QVERIFY2(!file.isEmpty(), qPrintable(error));
        QCOMPARE(QFileInfo(file).canonicalFilePath(), QFileInfo(db).canonicalFilePath());
        QCOMPARE(PostHistoryStore(db, true).databaseFile(), QString()); // not opened yet
        // SQLite's in-memory database stays one: no file, so no queue.
        PostHistoryStore memory(QStringLiteral(":memory:"), true);
        QVERIFY2(memory.initialize(&error), qPrintable(error));
        QCOMPARE(memory.dbPath(), QStringLiteral(":memory:"));
        QCOMPARE(memory.databaseFile(), QString());
        // A path, never a URI: its options would not survive the reopening.
        for (const QString &uri :
             { QStringLiteral("file::memory:"), QStringLiteral("file:%1?mode=ro").arg(db) })
            QVERIFY(openedFile(uri, &error).isEmpty());
        QVERIFY2(error.contains(QStringLiteral("URI")), qPrintable(error));
#ifndef Q_OS_WIN
        // Reached through a link: the very file, the same name for the locks.
        const QString alias = dir.filePath(QStringLiteral("alias.sqlite"));
        QVERIFY(QFile::link(db, alias));
        QCOMPARE(openedFile(alias, &error), file);
        // "link/..": opened, and named, as SQLite reads it (the link first, then
        // "..", since SQLite 3.37; lexically by older ones): the file named is
        // always the one that holds the database.
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("a/b")));
        QVERIFY(
            QFile::link(dir.filePath(QStringLiteral("a/b")), dir.filePath(QStringLiteral("l"))));
        const QString inA = QFileInfo(dir.filePath(QStringLiteral("a"))).canonicalFilePath();
        const QString inDir = QFileInfo(dir.path()).canonicalFilePath();
        auto eitherReading = [&](const QString &opened, const QString &name) {
            return (opened == inA + name || opened == inDir + name) && QFileInfo::exists(opened);
        };
        QVERIFY2(eitherReading(openedFile(dir.path() + QStringLiteral("/l/../x.sqlite"), &error),
                               QStringLiteral("/x.sqlite")),
                 qPrintable(error));
        // A link to a database not there yet: created, and named, where SQLite writes.
        QVERIFY(QFile::link(QStringLiteral("l/../future.sqlite"),
                            dir.filePath(QStringLiteral("dangling"))));
        QVERIFY2(eitherReading(openedFile(dir.filePath(QStringLiteral("dangling")), &error),
                               QStringLiteral("/future.sqlite")),
                 qPrintable(error));
        // Where SQLite cannot open, nothing is opened instead: a link loop, a
        // file taken for a folder (made here, whatever the reading above).
        {
            QFile plain(inA + QStringLiteral("/x.sqlite"));
            QVERIFY(plain.open(QIODevice::WriteOnly | QIODevice::Append));
        }
        QVERIFY(QFile::link(dir.filePath(QStringLiteral("loop")),
                            dir.filePath(QStringLiteral("loop"))));
        QVERIFY(openedFile(dir.filePath(QStringLiteral("loop")), &error).isEmpty());
        QVERIFY(openedFile(dir.path() + QStringLiteral("/a/x.sqlite/sub/../../y.sqlite"), &error)
                    .isEmpty());
        // No folder made by Qt's reading of "..": SQLite says the real one is missing.
        QVERIFY(openedFile(dir.path() + QStringLiteral("/l/../newdir/h.sqlite"), &error).isEmpty());
        QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("newdir"))));
        // U+FFFD in a name could stand for a byte that is no UTF-8: never opened,
        // even with a file of that very name there, lest it be another file.
        // (APFS allows no such name: nothing to tell there.)
        const QByteArray raw = QFile::encodeName(dir.path()) + "/raw-\xff.sqlite";
        const int rawFile = ::open(raw.constData(), O_CREAT | O_WRONLY, 0600);
        if (rawFile >= 0) {
            ::close(rawFile);
            QVERIFY(::symlink(raw.constData(),
                              QFile::encodeName(dir.filePath(QStringLiteral("to-raw"))).constData())
                    == 0);
            {
                QFile lookalike(dir.path() + QStringLiteral("/raw-\uFFFD.sqlite"));
                QVERIFY(lookalike.open(QIODevice::WriteOnly));
            }
            QVERIFY(openedFile(dir.filePath(QStringLiteral("to-raw")), &error).isEmpty());
            QVERIFY2(error.contains(QStringLiteral("read back")), qPrintable(error));
        }
#else
        // A short 8.3 name would keep a journal of its own: never opened by it,
        // the refusal naming the one to use.
        wchar_t shortName[MAX_PATH] = {};
        const DWORD length = ::GetShortPathNameW(reinterpret_cast<const wchar_t *>(
                                                     QDir::toNativeSeparators(db).utf16()),
                                                 shortName,
                                                 MAX_PATH);
        const QString shortPath = QString::fromWCharArray(shortName, int(length));
        if (length > 0 && QDir::fromNativeSeparators(shortPath) != db) {
            QVERIFY(openedFile(shortPath, &error).isEmpty());
            QVERIFY2(error.contains(file), qPrintable(error));
        }
#endif
        // Several names for one file: never opened, by either.
        const QString other = dir.filePath(QStringLiteral("other.sqlite"));
#ifndef Q_OS_WIN
        QVERIFY(::link(QFile::encodeName(db).constData(), QFile::encodeName(other).constData())
                == 0);
#else
        QVERIFY(::CreateHardLinkW(
            reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(other).utf16()),
            reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(db).utf16()),
            nullptr));
#endif
        QVERIFY(openedFile(db, &error).isEmpty());
        QVERIFY2(error.contains(QStringLiteral("hard links")), qPrintable(error));
        QVERIFY(openedFile(other, &error).isEmpty());
    }

    void aDatabaseWithSeveralNamesIsNeverOpened()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const qint64 a = f.add(QStringLiteral("a"));
        const QString gone = deadOwner(db);
        f.scalar(QStringLiteral("DELETE FROM post_queue"));
        f.scalar(QStringLiteral("UPDATE posts SET status='posting', owner_id=? WHERE id=?"),
                 { gone, a });
        const QString other = f.dir.filePath(QStringLiteral("other.sqlite"));
#ifndef Q_OS_WIN
        QVERIFY(::link(QFile::encodeName(db).constData(), QFile::encodeName(other).constData())
                == 0);
#else
        QVERIFY(::CreateHardLinkW(
            reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(other).utf16()),
            reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(db).utf16()),
            nullptr));
#endif
        // A journal per name: opened by none of them, nothing read nor normalized.
        for (const QString &name : { db, other }) {
            PostHistoryStore start(name, true);
            QString error;
            QVERIFY(!start.initialize(&error));
            QVERIFY2(error.contains(QStringLiteral("hard links")), qPrintable(error));
            QVERIFY(!start.markPostCrashedArticlesUnknown(&error));
        }
        QCOMPARE(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString(),
                 QStringLiteral("posting"));
        // One name again: opened, its owner proven gone, its post normalized.
        QVERIFY(QFile::remove(other));
        PostHistoryStore start(db, true);
        QString error;
        QVERIFY2(start.cleanupInvalidResumePosts(&error), qPrintable(error));
        QVERIFY(f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { a }).toString()
                != QStringLiteral("posting"));
    }

    void deadOwnersAreClaimedOnceAcrossProcesses()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const QString dead = deadOwner(db);
        QVERIFY(!dead.isEmpty());
        for (int i = 0; i < 4; ++i)
            f.add(QStringLiteral("d%1").arg(i));
        PostQueue second(f.adapter.get(), QStringLiteral("queue-B"));
        QVERIFY(second.submit(makeOptions(QStringLiteral("d4")), Origin::Quick).ok());
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=?"), { dead });
        // A live owner's lot, and one whose owner cannot be told, stay theirs.
        OwnerLock live(db);
        QVERIFY(live.acquire());
        PostQueue alive(f.adapter.get(), QStringLiteral("queue-L"));
        const qint64 l = alive.submit(makeOptions(QStringLiteral("l")), Origin::Quick)
                             .postIds.value(0);
        PostQueue odd(f.adapter.get(), QStringLiteral("queue-U"));
        const qint64 u = odd.submit(makeOptions(QStringLiteral("u")), Origin::Quick)
                             .postIds.value(0);
        f.scalar(QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"), { live.ownerId(), l });
        f.scalar(QStringLiteral("UPDATE posts SET owner_id='not-an-owner' WHERE id=?"), { u });
        // Each claimant keeps running, and its own lot, until all have said what
        // they took: one that ended would leave its lot to the next, rightly.
        const QString release = f.dir.filePath(QStringLiteral("release"));
        std::vector<std::unique_ptr<QProcess>> claimants;
        for (int i = 0; i < 3; ++i) {
            claimants.push_back(std::make_unique<QProcess>());
            claimants.back()->setProcessChannelMode(QProcess::ForwardedErrorChannel);
            claimants.back()->start(
                QCoreApplication::applicationFilePath(),
                { QStringLiteral("--claim"), db, QStringLiteral("claim-%1").arg(i), release });
        }
        QList<QByteArray> said;
        for (auto &claimant : claimants) {
            QVERIFY(QTest::qWaitFor([&claimant] { return claimant->canReadLine(); }, 30000)
                    || claimant->waitForReadyRead(30000));
            said << claimant->readLine();
        }
        QFile released(release);
        QVERIFY(released.open(QIODevice::WriteOnly));
        released.close();
        int queues = 0;
        int entries = 0;
        int winners = 0;
        for (int i = 0; i < 3; ++i) {
            QVERIFY(claimants.at(i)->waitForFinished(30000));
            QCOMPARE(claimants.at(i)->exitCode(), 0);
            const QList<QByteArray> counts = said.at(i).trimmed().split(' ');
            QCOMPARE(counts.size(), 5);
            queues += counts.at(0).toInt();
            entries += counts.at(1).toInt();
            winners += counts.at(1).toInt() > 0 ? 1 : 0;
            QVERIFY(counts.at(3).toInt() >= 1); // the live owner, at least
            QVERIFY(counts.at(4).toInt() >= 1); // the owner that cannot be told
        }
        QCOMPARE(winners, 1);
        QCOMPARE(queues, 2);
        QCOMPARE(entries, 5);
        QCOMPARE(f.scalar(QStringLiteral("SELECT COUNT(*) FROM post_queue WHERE queue_id IN "
                                         "('queue-A','queue-B')"))
                     .toInt(),
                 0);
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT owner_id FROM posts WHERE id=?"), { l }).toString(),
            live.ownerId());
        QCOMPARE(f.scalar(QStringLiteral("SELECT queue_id FROM post_queue WHERE post_id=?"), { u })
                     .toString(),
                 QStringLiteral("queue-U"));
        // Its lock taken while claimed, then let go with its lot: no file left.
        QVERIFY(!QFileInfo::exists(OwnerLock::lockPath(db, dead)));
    }

    void startsMigratingOneDatabaseTogetherAllSucceed()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("old.sqlite"));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                        QStringLiteral("v5-race"));
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE schema_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO schema_meta VALUES('version','5')")));
            QVERIFY(q.exec(QStringLiteral(
                "CREATE TABLE posts(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "created_at TEXT NOT NULL, started_at TEXT, finished_at TEXT,"
                "nzb_name TEXT NOT NULL, nzb_path TEXT, status TEXT NOT NULL,"
                "rar_pass TEXT, password_stored INTEGER DEFAULT 0, nb_files INTEGER DEFAULT 0)")));
            // No post in it: one that has some is converted with the user's word
            // only, by one ngPost alone (tst_HistoryUpgrade).
        }
        QSqlDatabase::removeDatabase(QStringLiteral("v5-race"));
        std::vector<std::unique_ptr<QProcess>> starts;
        for (int i = 0; i < 4; ++i) {
            starts.push_back(std::make_unique<QProcess>());
            starts.back()->setProcessChannelMode(QProcess::ForwardedErrorChannel);
            starts.back()->start(QCoreApplication::applicationFilePath(),
                                 { QStringLiteral("--initialize"), path });
        }
        for (auto &start : starts) {
            QVERIFY(start->waitForFinished(30000));
            QCOMPARE(start->exitCode(), 0);
        }
        PostHistoryStore store(path, true);
        QString error;
        QVERIFY2(store.initialize(&error), qPrintable(error));
        const QString name = QStringLiteral("v5-race-check");
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("SELECT value FROM schema_meta WHERE key='version'")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toString(), QStringLiteral("6"));
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM posts")));
            QVERIFY(q.next());
            QCOMPARE(q.value(0).toInt(), 0);
        }
        QSqlDatabase::removeDatabase(name);
    }

    void ownerLocksProveVitality()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("h.sqlite"));
        OwnerLock owner(db);
        QVERIFY(owner.acquire());
        QVERIFY(OwnerLock::isValidOwnerId(owner.ownerId()));
        QVERIFY(!OwnerLock::isValidOwnerId(QStringLiteral("../../etc/passwd")));
        QVERIFY(OwnerLock::ownersOnDisk(db).contains(owner.ownerId()));
        QCOMPARE(OwnerLock::probe(db, owner.ownerId()), OwnerLock::Vitality::Alive);
        const QString gone = QStringLiteral("0123abcd-0000-4000-8000-000000000000");
        std::unique_ptr<QLockFile> guard;
        QCOMPARE(OwnerLock::probe(db, gone, &guard), OwnerLock::Vitality::Dead);
        QVERIFY(guard && guard->isLocked()); // held until the claim is committed
        QCOMPARE(OwnerLock::probe(db, QStringLiteral("not-an-id")), OwnerLock::Vitality::Unknown);
        // Another machine's: neither gone nor known to run, and left as it is.
        const QString elsewhere = QStringLiteral("0123abcd-0000-4000-8000-000000000001");
        QFile lock(OwnerLock::lockPath(db, elsewhere));
        QVERIFY(lock.open(QIODevice::WriteOnly)
                && lock.write("1\nngPost\nanother-host-name\nnot-this-machine\n") > 0);
        lock.close();
        QCOMPARE(OwnerLock::probe(db, elsewhere), OwnerLock::Vitality::Unknown);
        QVERIFY(lock.exists());
    }

    // --- forward compatibility (AGENTS.md, history schema evolution) ---

    //! One statement on @p db through a connection of its own, which no guard
    //! of this version watches: what a newer ngPost writes.
    static bool raw(const QString &db, const QString &sql, const QVariantList &values = {})
    {
        static int connections = 0;
        const QString name = QStringLiteral("raw-%1").arg(++connections);
        bool ok = false;
        {
            QSqlDatabase c = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            c.setDatabaseName(db);
            if (c.open()) {
                QSqlQuery q(c);
                q.prepare(sql);
                for (const QVariant &v : values)
                    q.addBindValue(v);
                ok = q.exec();
                if (!ok)
                    qWarning("%s: %s", qPrintable(sql), qPrintable(q.lastError().text()));
            }
        }
        QSqlDatabase::removeDatabase(name);
        return ok;
    }

    //! What @p sql does on a connection of this version, its guards installed:
    //! its error, empty when it ran.
    static QString guarded(const QString &db, const QString &sql, const QVariantList &values)
    {
        QString error;
        const QString name = QStringLiteral("guarded");
        {
            QSqlDatabase c = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            c.setDatabaseName(db);
            if (!c.open() || !PostHistoryStore::installForeignGuards(c, &error)) {
                if (error.isEmpty())
                    error = QStringLiteral("<not open>");
            } else {
                QSqlQuery q(c);
                q.prepare(sql);
                for (const QVariant &v : values)
                    q.addBindValue(v);
                if (!q.exec())
                    error = q.lastError().text();
            }
        }
        QSqlDatabase::removeDatabase(name);
        return error;
    }

    //! The first value @p sql reads from @p db, through a connection of its own.
    static QVariant rawValue(const QString &db, const QString &sql)
    {
        QVariant value;
        const QString name = QStringLiteral("raw-value");
        {
            QSqlDatabase c = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            c.setDatabaseName(db);
            if (c.open()) {
                QSqlQuery q(c);
                if (q.exec(sql) && q.next())
                    value = q.value(0);
            }
        }
        QSqlDatabase::removeDatabase(name);
        return value;
    }

    //! Every row of @p post, wherever a post has rows, as text.
    static QString footprint(const QString &db, qint64 post)
    {
        static const QStringList queries = {
            QStringLiteral("SELECT * FROM posts WHERE id=:p"),
            QStringLiteral("SELECT * FROM post_files WHERE post_id=:p ORDER BY id"),
            QStringLiteral("SELECT a.* FROM post_articles a JOIN post_files f ON f.id=a.file_id "
                           "WHERE f.post_id=:p ORDER BY a.file_id, a.part"),
            QStringLiteral("SELECT * FROM post_info WHERE post_id=:p"),
            QStringLiteral("SELECT * FROM post_runs WHERE post_id=:p ORDER BY run_no"),
            QStringLiteral("SELECT * FROM post_queue WHERE post_id=:p"),
            QStringLiteral("SELECT * FROM post_queue_intents WHERE target_post_id=:p"),
            QStringLiteral("SELECT * FROM post_queue_orders WHERE queue_id IN (SELECT queue_id "
                           "FROM post_queue WHERE post_id=:p) ORDER BY restore_state"),
            QStringLiteral("SELECT * FROM post_path_refs WHERE post_id=:p ORDER BY id"),
        };
        QString text;
        const QString name = QStringLiteral("footprint");
        {
            QSqlDatabase c = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
            c.setDatabaseName(db);
            if (!c.open())
                return QStringLiteral("<not open>");
            for (const QString &sql : queries) {
                QSqlQuery q(c);
                q.prepare(sql);
                q.bindValue(QStringLiteral(":p"), post);
                if (!q.exec())
                    return q.lastError().text();
                while (q.next())
                    for (int i = 0; i < q.record().count(); ++i)
                        text += q.value(i).toString() + QLatin1Char('|');
                text += QLatin1Char('\n');
            }
        }
        QSqlDatabase::removeDatabase(name);
        return text;
    }

    //! A history a newer ngPost wrote, following the rules: a table and a
    //! column of its own (one under a name this version reads as an alias),
    //! its version, and the oldest one it lets write.
    void aNewerHistoryThatLetsThisVersionInOpensUnchanged()
    {
        Fixture f;
        const qint64 mine = f.add(QStringLiteral("mine"));
        QVERIFY(mine > 0);
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        QVERIFY(raw(db,
                    QStringLiteral("CREATE TABLE post_future(post_id INTEGER REFERENCES "
                                   "posts(id) ON DELETE CASCADE, detail TEXT)")));
        QVERIFY(raw(db, QStringLiteral("ALTER TABLE posts ADD COLUMN groups_text TEXT")));
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET groups_text='not.ours'")));
        QVERIFY(raw(db, QStringLiteral("UPDATE schema_meta SET value='7' WHERE key='version'")));
        QVERIFY(
            raw(db, QStringLiteral("INSERT INTO schema_meta(key, value) VALUES('compat', '6')")));
        const QString shapeSql = QStringLiteral(
            "SELECT group_concat(type || name || COALESCE(sql, ''), '|') FROM sqlite_master");
        const QString shape = f.scalar(shapeSql).toString();

        PostHistoryStore later(db, true);
        QString error;
        QVERIFY2(later.initialize(&error), qPrintable(error));
        later.setOwnerId(QStringLiteral("owner-L"));
        HistoryQueueStore adapter(&later);
        PostQueue queue(&adapter, QStringLiteral("queue-L"));
        const qint64 added = queue.submit(makeOptions(QStringLiteral("added")), Origin::Quick)
                                 .postIds.value(0);
        QVERIFY(added > 0);
        const QList<PostHistoryStore::PostSummary> posts = later.listPosts(QString(),
                                                                           QString(),
                                                                           false,
                                                                           &error);
        QCOMPARE(posts.size(), 2);
        for (const PostHistoryStore::PostSummary &post : posts) {
            QVERIFY(!post.foreign);
            QVERIFY(post.groups != QStringLiteral("not.ours")); // never its column for ours
        }
        QCOMPARE(f.scalar(QStringLiteral("SELECT value FROM schema_meta WHERE key='version'"))
                     .toString(),
                 QStringLiteral("7"));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT value FROM schema_meta WHERE key='compat'")).toString(),
            QStringLiteral("6"));
        QCOMPARE(f.scalar(shapeSql).toString(), shape); // no DDL
        QCOMPARE(f.scalar(QStringLiteral("PRAGMA integrity_check")).toString(),
                 QStringLiteral("ok"));
    }

    //! Refused, untouched, unless the newer history lets this version in and
    //! still holds all it needs; a v6 history of an earlier build gets its
    //! marker column.
    void aNewerHistoryIsWrittenOnlyWhereItSaysSo()
    {
        struct Case
        {
            const char *compat;
            const char *change;
            const char *refusal;
        };
        const Case cases[] = {
            { nullptr, nullptr, "newer ngPost" },
            { "7", nullptr, "newer ngPost" },
            { "six", nullptr, "invalid history schema compatibility" },
            { "8", nullptr, "invalid history schema compatibility" },
            { "6", "DROP TABLE post_source_inventory", "history_shape" },
            { "6",
              "DROP INDEX idx_posts_min_schema;ALTER TABLE posts DROP COLUMN min_schema",
              "history_shape" },
            { "6", "DROP INDEX post_path_refs_live_nzb", "history_shape" },
            { "6", "DROP INDEX idx_posts_min_schema", "history_shape" },
        };
        for (const Case &c : cases) {
            QTemporaryDir dir;
            const QString db = dir.filePath(QStringLiteral("h.sqlite"));
            {
                PostHistoryStore first(db, true);
                QVERIFY(first.initialize());
            }
            QVERIFY(
                raw(db, QStringLiteral("UPDATE schema_meta SET value='7' WHERE key='version'")));
            if (c.compat)
                QVERIFY(
                    raw(db,
                        QStringLiteral("INSERT INTO schema_meta(key, value) VALUES('compat', ?)"),
                        { QString::fromLatin1(c.compat) }));
            if (c.change)
                for (const QString &sql : QString::fromLatin1(c.change).split(QLatin1Char(';')))
                    QVERIFY(raw(db, sql));
            PostHistoryStore store(db, true);
            QString error;
            QVERIFY2(!store.initialize(&error), c.refusal);
            const QString what = QStringLiteral("compat %1, %2")
                                     .arg(QLatin1String(c.compat ? c.compat : "absent"),
                                          QLatin1String(c.change ? c.change : "unchanged"));
            QVERIFY2(error.contains(QLatin1String(c.refusal)),
                     qPrintable(QStringLiteral("%1: %2").arg(what, error)));
            QCOMPARE(rawValue(db,
                              QStringLiteral("SELECT value FROM schema_meta WHERE "
                                             "key='version'")),
                     QVariant(QStringLiteral("7"))); // nothing written
        }
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("h.sqlite"));
        {
            PostHistoryStore first(db, true);
            QVERIFY(first.initialize());
        }
        QVERIFY(raw(db, QStringLiteral("DROP INDEX idx_posts_min_schema")));
        QVERIFY(raw(db, QStringLiteral("ALTER TABLE posts DROP COLUMN min_schema")));
        PostHistoryStore store(db, true);
        QString error;
        QVERIFY2(store.initialize(&error), qPrintable(error));
        QVERIFY2(store.isForeignPost(0, &error).has_value(), qPrintable(error)); // column back
        QCOMPARE(rawValue(db,
                          QStringLiteral("SELECT COUNT(*) FROM sqlite_master WHERE "
                                         "name='idx_posts_min_schema'"))
                     .toInt(),
                 1);
    }

    //! A post a newer ngPost marked is never swept at a start, resumed,
    //! deleted, purged or abandoned here; the same post unmarked is.
    void postsOfANewerNgPostAreLeftAlone()
    {
        Fixture f;
        const qint64 marked = f.add(QStringLiteral("marked"));
        const qint64 plain = f.add(QStringLiteral("plain"));
        QVERIFY(f.queue->remove({ marked, plain }, RemovePolicy::Default, f.queue->view()).ok());
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        for (const qint64 post : { marked, plain }) {
            QVERIFY(
                raw(db,
                    QStringLiteral("UPDATE posts SET status='posting', owner_id=NULL, "
                                   "has_password=1, password_stored=1, rar_pass='s' WHERE id=?"),
                    { post }));
            QVERIFY(raw(db,
                        QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                       "size_bytes, total_articles, status) VALUES(?, 1, "
                                       "'/m/x.bin', 100, 2, 'posting')"),
                        { post }));
            QVERIFY(raw(db,
                        QStringLiteral("INSERT INTO post_articles(file_id, part, status) SELECT "
                                       "id, 1, 'posting' FROM post_files WHERE post_id=?"),
                        { post }));
        }
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET min_schema=7 WHERE id=?"), { marked }));
        const QString before = footprint(db, marked);

        PostHistoryStore classic(db, true);
        QString error;
        QVERIFY2(classic.markPostCrashedArticlesUnknown(&error), qPrintable(error));
        QVERIFY2(classic.cleanupInvalidResumePosts(&error), qPrintable(error));
        QVERIFY2(classic.normalizeAcquiredPosts(false, &error), qPrintable(error));
        QCOMPARE(
            f.scalar(QStringLiteral("SELECT status FROM posts WHERE id=?"), { plain }).toString(),
            QStringLiteral("resumable"));
        QCOMPARE(footprint(db, marked), before);

        QList<qint64> candidates;
        for (const PostHistoryStore::PostSummary &s : classic.resumeCandidates(&error))
            candidates << s.id;
        QCOMPARE(candidates, QList<qint64>{ plain });
        for (const PostHistoryStore::PostSummary &s : classic.listPosts())
            QCOMPARE(s.foreign, s.id == marked);
        QCOMPARE(classic.isForeignPost(marked), std::optional<bool>(true));
        QCOMPARE(classic.isForeignPost(plain), std::optional<bool>(false));
        QVERIFY(!classic.refuseForeignPost(marked, &error));
        QVERIFY(error.startsWith(QStringLiteral("foreign_post:")));

        // Every change of it fails in its own transaction (the guards).
        const QList<std::function<bool(QString *)>> changes = {
            [&](QString *e) { return classic.deletePost(marked, e); },
            [&](QString *e) { return classic.purgePassword(marked, e); },
            [&](QString *e) { return classic.purgeResumeData(marked, e); },
            [&](QString *e) { return classic.setPostAbandoned(marked, e); },
            [&](QString *e) { return classic.markPostResuming(marked, e); },
            [&](QString *e) {
            return classic.updatePostStatus(marked, QStringLiteral("failed"), 1, 2, 2, 0, {}, e);
        },
        };
        for (const auto &change : changes) {
            error.clear();
            QVERIFY(!change(&error));
            QVERIFY2(error.contains(QStringLiteral("foreign_post")), qPrintable(error));
        }
        QCOMPARE(footprint(db, marked), before);
        QVERIFY2(classic.deletePost(plain, &error), qPrintable(error));
    }

    //! A queue a newer ngPost left with one of its own posts in it stays as it
    //! is, every entry, its order and its intent: neither claimed nor swept.
    //! Another dead owner's queue is claimed as ever.
    void aQueueHoldingAPostOfANewerNgPostIsLeftWhole()
    {
        Fixture f;
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const QString newer = deadOwner(db);
        const QString older = deadOwner(db);
        PostQueue mixed(f.adapter.get(), QStringLiteral("queue-X"));
        PostQueue plain(f.adapter.get(), QStringLiteral("queue-Y"));
        const qint64 x1 = mixed.submit(makeOptions(QStringLiteral("x1")), Origin::Quick)
                              .postIds.value(0);
        const qint64 x2 = mixed.submit(makeOptions(QStringLiteral("x2")), Origin::Quick)
                              .postIds.value(0);
        const qint64 y1 = plain.submit(makeOptions(QStringLiteral("y1")), Origin::Quick)
                              .postIds.value(0);
        QVERIFY(x1 > 0 && x2 > 0 && y1 > 0);
        QVERIFY(raw(db,
                    QStringLiteral("UPDATE posts SET owner_id=? WHERE id IN (?, ?)"),
                    { newer, x1, x2 }));
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET owner_id=? WHERE id=?"), { older, y1 }));
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET min_schema=7 WHERE id=?"), { x2 }));
        // x1 was posting when its ngPost stopped, and wanted to go first.
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET status='posting' WHERE id=?"), { x1 }));
        QVERIFY(raw(db,
                    QStringLiteral("INSERT INTO post_files(post_id, ordinal, original_path, "
                                   "size_bytes, total_articles, status) VALUES(?, 1, '/m/x1.bin', "
                                   "100, 1, 'posting')"),
                    { x1 }));
        QVERIFY(raw(db,
                    QStringLiteral("INSERT INTO post_articles(file_id, part, status) SELECT id, "
                                   "1, 'posting' FROM post_files WHERE post_id=?"),
                    { x1 }));
        QVERIFY(raw(db,
                    QStringLiteral("INSERT INTO post_queue_intents(intent_id, queue_id, "
                                   "target_post_id, target_recipe_revision, active_run_id, state, "
                                   "created_at) SELECT 'intent-x', 'queue-X', post_id, 0, run_id, "
                                   "'pending', '2026-01-01T00:00:00' FROM post_queue WHERE "
                                   "post_id=?"),
                    { x1 }));
        const QString x1Before = footprint(db, x1);
        const QString x2Before = footprint(db, x2);

        PostHistoryStore claimant(db, true);
        QString error;
        QVERIFY2(claimant.initialize(&error), qPrintable(error));
        OwnerLock self(claimant.databaseFile());
        QVERIFY2(self.acquire(&error), qPrintable(error));
        claimant.setOwnerId(self.ownerId());
        QVERIFY2(claimant.markPostCrashedArticlesUnknown(&error), qPrintable(error));
        const orphanclaims::Result claimed = orphanclaims::claim(claimant,
                                                                 claimant.databaseFile(),
                                                                 QStringLiteral("queue-S"),
                                                                 Domain::Session);
        QVERIFY2(claimed.error.isEmpty(), qPrintable(claimed.error));
        QCOMPARE(claimed.queues, 1);
        QCOMPARE(claimed.entries, 1);
        QVERIFY2(claimant.normalizeAcquiredPosts(true, &error), qPrintable(error));
        QCOMPARE(footprint(db, x1), x1Before);
        QCOMPARE(footprint(db, x2), x2Before);
        const auto recover = claimant.postsToRecover(&error);
        QVERIFY2(recover, qPrintable(error));
        QCOMPARE(*recover, QList<qint64>{ y1 });
        HistoryQueueStore adapter(&claimant);
        PostQueue session(&adapter, QStringLiteral("queue-S"));
        QVERIFY(session.load());
        QCOMPARE(session.order(Domain::Session), QList<qint64>{ y1 });
        // Past every filter, a connection of this version refuses to change x1
        // or its queue as it refuses x2, and changes the other queue.
        const QString orders = QStringLiteral(
            "UPDATE post_queue_orders SET order_revision=order_revision+1 WHERE "
            "queue_id=(SELECT queue_id FROM post_queue WHERE post_id=?)");
        const QStringList refused{
            QStringLiteral("UPDATE posts SET status='failed' WHERE id=?"),
            QStringLiteral("DELETE FROM posts WHERE id=?"),
            QStringLiteral("UPDATE post_articles SET status='posted' WHERE file_id IN (SELECT id "
                           "FROM post_files WHERE post_id=?)"),
            QStringLiteral("UPDATE post_queue SET position=position+1 WHERE post_id=?"),
            orders,
        };
        for (const QString &sql : refused)
            QVERIFY2(guarded(db, sql, { x1 }).contains(QLatin1String("foreign_post")),
                     qPrintable(sql));
        QVERIFY(rawValue(db,
                         QStringLiteral("SELECT COUNT(*) FROM post_queue_orders WHERE "
                                        "queue_id='queue-X'"))
                    .toInt()
                > 0);
        QCOMPARE(guarded(db, orders, { y1 }), QString());
        QCOMPARE(footprint(db, x1), x1Before);
        QCOMPARE(footprint(db, x2), x2Before);
    }

    //! A place a post of a newer ngPost holds is told, by its key, its folder
    //! or a link to either; nothing is even resolved when no such post holds one.
    void aPlaceHeldByANewerPostIsTold()
    {
        Fixture f;
        const qint64 post = f.add(QStringLiteral("held"));
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        const QString held = f.dir.filePath(QStringLiteral("held.bin"));
        {
            QFile file(held);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("x");
        }
        QString error;
        const auto key = pathkey::of(held, &error, pathkey::Last::Entry);
        QVERIFY2(key, qPrintable(error));
        QVERIFY(raw(db,
                    QStringLiteral("INSERT INTO post_path_refs(post_id, run_id, role, path_key, "
                                   "scope, access) VALUES(?, NULL, 'source', ?, 'exact', 'read')"),
                    { post, *key }));
        QCOMPARE(f.store->placeHeldByNewer(held, false, true, &error), std::optional<qint64>(0));
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET min_schema=7 WHERE id=?"), { post }));
        QCOMPARE(f.store->placeHeldByNewer(held, false, true, &error), std::optional<qint64>(post));
        QCOMPARE(f.store->placeHeldByNewer(held, false, false, &error),
                 std::optional<qint64>(post));
        QCOMPARE(f.store->placeHeldByNewer(f.dir.path(), true, true, &error),
                 std::optional<qint64>(post));
        QCOMPARE(f.store->placeHeldByNewer(f.dir.filePath(QStringLiteral("other.bin")),
                                           false,
                                           true,
                                           &error),
                 std::optional<qint64>(0));
        // Below it: writing there would make a folder of the place it holds.
        QCOMPARE(
            f.store->placeHeldByNewer(held + QStringLiteral("/sheet.txt"), false, false, &error),
            std::optional<qint64>(post));
#ifndef Q_OS_WIN
        // Through a link: QSaveFile writes where it leads, a recursive
        // removal empties the folder it leads to.
        const QString fileLink = f.dir.filePath(QStringLiteral("alias.bin"));
        const QString folderLink = f.dir.filePath(QStringLiteral("alias-dir"));
        QVERIFY(QFile::link(held, fileLink));
        QVERIFY(QFile::link(f.dir.path(), folderLink));
        QCOMPARE(f.store->placeHeldByNewer(fileLink, false, false, &error),
                 std::optional<qint64>(post));
        QCOMPARE(f.store->placeHeldByNewer(folderLink, true, true, &error),
                 std::optional<qint64>(post));
#endif
    }

    //! Every connection of this version refuses to change such a post, the
    //! one opened before it was marked and one a later thread opens alike,
    //! and keeps writing every other post (out of its queue: a queue holding
    //! it is left whole, see aQueueHoldingAPostOfANewerNgPostIsLeftWhole).
    void everyConnectionRefusesToChangeAPostOfANewerNgPost()
    {
        Fixture f;
        const qint64 marked = f.add(QStringLiteral("marked"));
        const qint64 plain = f.add(QStringLiteral("plain"));
        QVERIFY(f.queue->remove({ marked, plain }, RemovePolicy::Default, f.queue->view()).ok());
        const QString db = f.dir.filePath(QStringLiteral("history.sqlite"));
        QVERIFY(raw(db, QStringLiteral("UPDATE posts SET min_schema=7 WHERE id=?"), { marked }));
        const QString before = footprint(db, marked);
        auto change = [&f](qint64 post) {
            QString error;
            const bool ok = f.store->updatePostStatus(post,
                                                      QStringLiteral("failed"),
                                                      1,
                                                      1,
                                                      1,
                                                      0,
                                                      QString(),
                                                      &error);
            return std::make_pair(ok, error);
        };
        const auto here = change(marked);
        QVERIFY(!here.first);
        QVERIFY2(here.second.contains(QStringLiteral("foreign_post")), qPrintable(here.second));
        auto elsewhere = std::async(std::launch::async, [&] { return change(marked); }).get();
        QVERIFY(!elsewhere.first);
        QVERIFY2(elsewhere.second.contains(QStringLiteral("foreign_post")),
                 qPrintable(elsewhere.second));
        QCOMPARE(footprint(db, marked), before);
        const auto other = change(plain);
        QVERIFY2(other.first, qPrintable(other.second));
    }
};

namespace store_test_main
{
QTEST_GUILESS_MAIN(tst_QueueStoreSqlite)
}

//! Another ngPost reserving a place: --reserve <db> <post> <run> <key>.
//! 0 reserved, 3 held by another post, 4 any other failure.
static int reserveAsAnotherProcess(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    PostHistoryStore store(args.at(2), true);
    store.setOwnerId(QStringLiteral("owner-A"));
    PostHistoryStore::PathRef ref;
    ref.role = QStringLiteral("nzb");
    ref.key = args.at(5);
    ref.scope = QStringLiteral("exact");
    ref.access = QStringLiteral("write");
    QString error;
    if (store.reservePaths(args.at(3).toLongLong(), args.at(4), { ref }, &error))
        return 0;
    qWarning("%s", qPrintable(error));
    return error.startsWith(QStringLiteral("path_reserved")) ? 3 : 4;
}

//! Another ngPost admitting a post: --admit <db> <owner> <queue> <nzb path>.
//! Prints the NZB destination its admission was given.
static int admitAsAnotherProcess(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    PostHistoryStore store(args.at(2), true);
    store.setOwnerId(args.at(3));
    HistoryQueueStore adapter(&store);
    PostQueue queue(&adapter, args.at(4));
    PersistedQueueOptions o = makeOptions(QStringLiteral("race"));
    o.job.nzbFilePath = args.at(5);
    const QueueCommandResult admitted = queue.submit(o, Origin::Quick, 0);
    const QueueEntry *entry = queue.find(admitted.postIds.value(0));
    if (!admitted.ok() || !entry) {
        qWarning("%s", qPrintable(admitted.message));
        return 4;
    }
    std::printf("%s\n", qPrintable(entry->options.job.nzbFilePath));
    return 0;
}

//! Another ngPost starting: --claim <db> <its queue> <release>. Claims what
//! owners proven gone left; prints "queues entries journals alive uncertain",
//! then keeps running, its lock held, until file <release> exists.
static int claimAsAnotherProcess(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    // The locks live by the file SQLite opened.
    PostHistoryStore store(args.at(2), true);
    if (!store.initialize())
        return 4;
    const QString space = store.dbPath();
    OwnerLock self(space);
    if (!self.acquire())
        return 4;
    store.setOwnerId(self.ownerId());
    const orphanclaims::Result claimed = orphanclaims::claim(store,
                                                             space,
                                                             args.at(3),
                                                             Domain::Session);
    if (!claimed.error.isEmpty()) {
        qWarning("%s", qPrintable(claimed.error));
        return 4;
    }
    std::printf("%d %d %d %d %d\n",
                claimed.queues,
                claimed.entries,
                claimed.journals,
                static_cast<int>(claimed.alive.size()),
                static_cast<int>(claimed.uncertain.size()));
    std::fflush(stdout);
    QElapsedTimer waited;
    waited.start();
    while (!QFileInfo::exists(args.at(4)) && waited.elapsed() < 60000)
        QThread::msleep(20);
    return 0;
}

//! Another ngPost opening the history: --initialize <db>.
static int initializeAsAnotherProcess(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    PostHistoryStore store(app.arguments().at(2), true);
    QString error;
    if (store.initialize(&error))
        return 0;
    qWarning("%s", qPrintable(error));
    return 4;
}

int main(int argc, char *argv[])
{
    if (argc == 5 && std::strcmp(argv[1], "--claim") == 0)
        return claimAsAnotherProcess(argc, argv);
    if (argc == 3 && std::strcmp(argv[1], "--initialize") == 0)
        return initializeAsAnotherProcess(argc, argv);
    if (argc == 6 && std::strcmp(argv[1], "--reserve") == 0)
        return reserveAsAnotherProcess(argc, argv);
    if (argc == 6 && std::strcmp(argv[1], "--admit") == 0)
        return admitAsAnotherProcess(argc, argv);
    return store_test_main::main(argc, argv);
}

#include "tst_QueueStoreSqlite.moc"
